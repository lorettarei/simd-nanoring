#pragma once
#include "itch_messages.h"
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <array>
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
    char side;
    bool occupied = false;
};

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

// Single-symbol order book with sorted price levels
// Maintains top-of-book (BBO) for signal generation
class OrderBook {
public:
    // Levels are a sorted vector, best price first. The initial reservation
    // covers typical depth; deeper books grow instead of dropping levels.
    static constexpr size_t RESERVED_LEVELS = 256;

    OrderBook() {
        bid_levels_.reserve(RESERVED_LEVELS);
        ask_levels_.reserve(RESERVED_LEVELS);
    }

    struct Stats {
        uint64_t adds = 0;
        uint64_t executes = 0;
        uint64_t deletes = 0;
        uint64_t replaces = 0;
        uint64_t bbo_changes = 0;
    };

    void apply(const DecodedOrder& order) {
        switch (order.type) {
            case DecodedOrder::Type::Add:
                handle_add(order);
                break;
            case DecodedOrder::Type::Execute:
                handle_execute(order);
                break;
            case DecodedOrder::Type::Delete:
                handle_delete(order);
                break;
            case DecodedOrder::Type::Replace:
                handle_replace(order);
                break;
        }
    }

    uint32_t best_bid() const { return best_bid_price_; }
    uint32_t best_ask() const { return best_ask_price_; }
    uint32_t spread() const {
        if (best_ask_price_ == 0 || best_bid_price_ == 0) return 0;
        return best_ask_price_ - best_bid_price_;
    }
    size_t bid_depth() const { return bid_levels_.size(); }
    size_t ask_depth() const { return ask_levels_.size(); }
    const Stats& stats() const { return stats_; }

    // Snapshot of one side, best price first (for tests / inspection).
    std::vector<PriceLevel> levels(char side) const { return side == 'B' ? bid_levels_ : ask_levels_; }
    size_t live_order_count() const { return live_orders_.size(); }

    // Pre-size the live-order map so growth/allocation happens before timing.
    void reserve_orders(size_t n = FlatOrderMap::DEFAULT_CAPACITY) { live_orders_.reserve(n); }

private:
    std::vector<PriceLevel> bid_levels_;  // descending: best bid first
    std::vector<PriceLevel> ask_levels_;  // ascending: best ask first

    uint32_t best_bid_price_ = 0;
    uint32_t best_ask_price_ = 0;

    FlatOrderMap live_orders_;
    Stats stats_;

    void handle_add(const DecodedOrder& order) {
        stats_.adds++;

        LiveOrder lo{order.order_ref, order.price, order.shares, order.side, true};
        live_orders_.insert(order.order_ref, lo);

        if (order.side == 'B') {
            add_to_levels(bid_levels_, order.price, order.shares, true);
            if (order.price > best_bid_price_) {
                best_bid_price_ = order.price;
                stats_.bbo_changes++;
            }
        } else {
            add_to_levels(ask_levels_, order.price, order.shares, false);
            if (best_ask_price_ == 0 || order.price < best_ask_price_) {
                best_ask_price_ = order.price;
                stats_.bbo_changes++;
            }
        }
    }

    void handle_execute(const DecodedOrder& order) {
        stats_.executes++;
        LiveOrder* lo = live_orders_.find(order.order_ref);
        if (!lo) return;

        uint32_t exec_shares = order.shares;
        if (exec_shares > lo->remaining_shares) exec_shares = lo->remaining_shares;

        // A partial fill reduces the level's shares; only a full fill removes
        // the order from the level's order count.
        bool order_done = exec_shares == lo->remaining_shares;
        if (lo->side == 'B') {
            remove_from_levels(bid_levels_, lo->price, exec_shares, order_done, true);
        } else {
            remove_from_levels(ask_levels_, lo->price, exec_shares, order_done, false);
        }

        lo->remaining_shares -= exec_shares;
        if (lo->remaining_shares == 0) {
            char side = lo->side;
            uint32_t price = lo->price;
            live_orders_.erase(order.order_ref);
            recalculate_bbo(side, price);
        }
    }

    void handle_delete(const DecodedOrder& order) {
        stats_.deletes++;
        LiveOrder* lo = live_orders_.find(order.order_ref);
        if (!lo) return;

        if (lo->side == 'B') {
            remove_from_levels(bid_levels_, lo->price, lo->remaining_shares, true, true);
        } else {
            remove_from_levels(ask_levels_, lo->price, lo->remaining_shares, true, false);
        }

        char side = lo->side;
        uint32_t price = lo->price;
        live_orders_.erase(order.order_ref);
        recalculate_bbo(side, price);
    }

    void handle_replace(const DecodedOrder& order) {
        stats_.replaces++;
        LiveOrder* lo = live_orders_.find(order.order_ref);
        if (!lo) return;

        char side = lo->side;

        // Remove old
        if (side == 'B') {
            remove_from_levels(bid_levels_, lo->price, lo->remaining_shares, true, true);
        } else {
            remove_from_levels(ask_levels_, lo->price, lo->remaining_shares, true, false);
        }
        live_orders_.erase(order.order_ref);

        // Add new
        LiveOrder new_lo{order.new_order_ref, order.price, order.shares, side, true};
        live_orders_.insert(order.new_order_ref, new_lo);

        if (side == 'B') {
            add_to_levels(bid_levels_, order.price, order.shares, true);
        } else {
            add_to_levels(ask_levels_, order.price, order.shares, false);
        }

        recalculate_bbo_full();
    }

    // Binary search for price in a sorted level array.
    // Bid levels: sorted descending (best bid first).
    // Ask levels: sorted ascending (best ask first).
    // Returns index where price is found, or insertion point (as negative - 1).
    static std::ptrdiff_t binary_find(const std::vector<PriceLevel>& levels, uint32_t price,
                               bool descending) {
        std::ptrdiff_t lo = 0, hi = static_cast<std::ptrdiff_t>(levels.size()) - 1;
        while (lo <= hi) {
            std::ptrdiff_t mid = (lo + hi) >> 1;
            if (levels[mid].price == price) return mid;
            bool go_right = descending ? (levels[mid].price > price)
                                       : (levels[mid].price < price);
            if (go_right) lo = mid + 1;
            else hi = mid - 1;
        }
        return -(lo + 1); // insertion point encoded as negative
    }

    static void add_to_levels(std::vector<PriceLevel>& levels, uint32_t price,
                              uint32_t shares, bool descending) {
        std::ptrdiff_t idx = binary_find(levels, price, descending);
        if (idx >= 0) {
            levels[idx].total_shares += shares;
            levels[idx].order_count++;
            return;
        }
        size_t insert_pos = static_cast<size_t>(-(idx + 1));
        levels.insert(levels.begin() + static_cast<std::ptrdiff_t>(insert_pos), PriceLevel{price, shares, 1});
    }

    // Take `shares` out of the level at `price`. `order_done` means the order
    // itself leaves the book (full fill, delete, replace). The level is
    // removed once its last order is gone.
    static void remove_from_levels(std::vector<PriceLevel>& levels, uint32_t price,
                                   uint32_t shares, bool order_done, bool descending) {
        std::ptrdiff_t idx = binary_find(levels, price, descending);
        if (idx < 0) return;

        PriceLevel& lv = levels[static_cast<size_t>(idx)];
        lv.total_shares -= shares;
        if (order_done) lv.order_count--;
        if (lv.order_count == 0) levels.erase(levels.begin() + idx);
    }

    void recalculate_bbo(char side, uint32_t removed_price) {
        if (side == 'B' && removed_price == best_bid_price_) {
            recalculate_best_bid();
            stats_.bbo_changes++;
        } else if (side == 'S' && removed_price == best_ask_price_) {
            recalculate_best_ask();
            stats_.bbo_changes++;
        }
    }

    void recalculate_bbo_full() {
        recalculate_best_bid();
        recalculate_best_ask();
        stats_.bbo_changes++;
    }

    // Sorted descending — best bid is simply the first valid level
    void recalculate_best_bid() {
        best_bid_price_ = bid_levels_.empty() ? 0 : bid_levels_[0].price;
    }

    // Sorted ascending — best ask is simply the first valid level
    void recalculate_best_ask() {
        best_ask_price_ = ask_levels_.empty() ? 0 : ask_levels_[0].price;
    }
};

// Sharded book manager — each shard owns a subset of symbols.
// Uses a small open-addressed map for symbol→book index lookup.
class ShardedBookManager {
public:
    static constexpr size_t MAX_SYMBOLS_PER_SHARD = 512;
    static constexpr size_t SYMBOL_MAP_CAPACITY = 1024; // power of 2, load factor < 0.5

    ShardedBookManager() {
        symbol_keys_.resize(SYMBOL_MAP_CAPACITY, 0);
        symbol_vals_.resize(SYMBOL_MAP_CAPACITY, EMPTY_VAL);
    }

    void apply(const DecodedOrder& order) {
        size_t book_idx = find_or_insert_symbol(order.ticker_key);
        if (book_idx == FULL) return;
        books_[book_idx].apply(order);
        total_messages_++;
    }

    size_t total_messages() const { return total_messages_; }
    size_t symbol_count() const { return book_count_; }

    // Create the book for `ticker_key` ahead of time (e.g. from the ITCH
    // Stock Directory before the open) so its 24MB order map is allocated
    // outside the measured region. Unregistered symbols still work: they are
    // created on first sight, with the same capacity, inside apply().
    void register_symbol(uint64_t ticker_key) { (void)find_or_insert_symbol(ticker_key); }

    // fn(ticker_key, const OrderBook&) for every symbol this shard owns.
    template <typename F>
    void for_each_book(F&& fn) const {
        for (size_t i = 0; i < SYMBOL_MAP_CAPACITY; i++)
            if (symbol_vals_[i] != EMPTY_VAL) fn(symbol_keys_[i], books_[symbol_vals_[i]]);
    }

    const OrderBook* get_book(uint64_t ticker_key) const {
        size_t mask = SYMBOL_MAP_CAPACITY - 1;
        size_t idx = symbol_hash(ticker_key) & mask;
        for (size_t probe = 0; probe < SYMBOL_MAP_CAPACITY; probe++) {
            if (symbol_vals_[idx] == EMPTY_VAL) return nullptr;
            if (symbol_keys_[idx] == ticker_key) return &books_[symbol_vals_[idx]];
            idx = (idx + 1) & mask;
        }
        return nullptr;
    }

private:
    static constexpr size_t EMPTY_VAL = ~size_t(0);
    static constexpr size_t FULL = ~size_t(0);

    std::vector<uint64_t> symbol_keys_;
    std::vector<size_t> symbol_vals_;
    std::array<OrderBook, MAX_SYMBOLS_PER_SHARD> books_;
    size_t book_count_ = 0;
    size_t total_messages_ = 0;

    static inline size_t symbol_hash(uint64_t key) {
        key ^= key >> 33;
        key *= 0xff51afd7ed558ccdULL;
        key ^= key >> 33;
        return static_cast<size_t>(key);
    }

    size_t find_or_insert_symbol(uint64_t ticker_key) {
        size_t mask = SYMBOL_MAP_CAPACITY - 1;
        size_t idx = symbol_hash(ticker_key) & mask;
        for (size_t probe = 0; probe < SYMBOL_MAP_CAPACITY; probe++) {
            if (symbol_vals_[idx] == EMPTY_VAL) {
                if (book_count_ >= MAX_SYMBOLS_PER_SHARD) return FULL;
                symbol_keys_[idx] = ticker_key;
                symbol_vals_[idx] = book_count_;
                books_[book_count_].reserve_orders();
                book_count_++;
                return symbol_vals_[idx];
            }
            if (symbol_keys_[idx] == ticker_key) return symbol_vals_[idx];
            idx = (idx + 1) & mask;
        }
        return FULL;
    }
};
