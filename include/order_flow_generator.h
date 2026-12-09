#pragma once
// Deterministic generator of *valid* ITCH-like order flow.
//
// Unlike a stream of independent random messages, every Execute / Delete /
// Replace refers to an order that is live at that moment, so every code path
// of the book is exercised. Same seed + same Config => identical stream.
//
// Edge cases produced on purpose:
//   - partial executions and full executions (order + possibly level removed)
//   - partial cancels (ITCH 'X'), which never remove the order
//   - many orders resting at the same price (narrow, geometric depth profile)
//   - Replace to a new price and Replace at the same price
//   - deep books (more price levels than a fixed-size level array can hold)
//   - bids strictly below asks (book is never crossed)

#include "itch_messages.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <random>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

class OrderFlowGenerator {
public:
    struct Config {
        uint64_t seed = 42;
        size_t num_symbols = 64;
        // Message mix in percent (must sum to 100). Default is roughly the
        // shape of a real TotalView-ITCH day: mostly adds and deletes.
        int pct_add = 45;
        int pct_execute = 8;
        int pct_cancel = 2;    // partial cancels (ITCH 'X')
        int pct_delete = 35;
        int pct_replace = 10;
        // Symbol activity: 0 = uniform; s > 0 = Zipf(s) over symbols, i.e.
        // symbol i gets weight 1/(i+1)^s. Real feeds are heavily skewed.
        double zipf_s = 0.0;
        // Depth profile: level offset from the inside is geometric(p_depth),
        // capped at max_depth ticks. Smaller p => deeper books.
        double p_depth = 0.08;
        uint32_t max_depth = 1000;
        uint32_t tick = 100;          // $0.01 with 4 implied decimals
        uint32_t max_shares = 1000;
        // Cap on live orders per symbol; beyond it, Adds turn into Deletes.
        size_t max_live_per_symbol = 20000;
    };

    explicit OrderFlowGenerator(const Config& cfg) : cfg_(cfg), rng_(cfg.seed) {
        if (cfg_.pct_add + cfg_.pct_execute + cfg_.pct_cancel + cfg_.pct_delete + cfg_.pct_replace != 100)
            throw std::invalid_argument("OrderFlowGenerator: message mix must sum to 100");
        if (cfg_.num_symbols == 0 || cfg_.num_symbols >= 65535)
            throw std::invalid_argument("OrderFlowGenerator: num_symbols must be in [1, 65534]");
        symbols_.resize(cfg_.num_symbols);
        std::vector<double> w(cfg_.num_symbols, 1.0);
        for (size_t s = 0; s < w.size() && cfg_.zipf_s > 0; s++)
            w[s] = 1.0 / std::pow(static_cast<double>(s + 1), cfg_.zipf_s);
        symbol_dist_ = std::discrete_distribution<size_t>(w.begin(), w.end());
        std::uniform_int_distribution<uint32_t> mid_dist(10 * 10000, 500 * 10000);  // $10..$500
        for (size_t s = 0; s < cfg_.num_symbols; s++) {
            Symbol& sym = symbols_[s];
            sym.key = make_ticker_key(s);
            sym.locate = locate_of(s);
            // Mid sits on the tick grid; bids <= mid - tick, asks >= mid + tick.
            sym.mid = (mid_dist(rng_) / cfg_.tick) * cfg_.tick;
            if (sym.mid < (cfg_.max_depth + 2) * cfg_.tick) sym.mid = (cfg_.max_depth + 2) * cfg_.tick;
        }
    }

    static std::string ticker_name(size_t s) {
        // "S0000000", "S0000001", ... — 8 bytes, unique per index.
        std::string t = "S0000000";
        for (int i = 7; i >= 1 && s; i--, s /= 10) t[i] = static_cast<char>('0' + s % 10);
        return t;
    }

    static uint64_t make_ticker_key(size_t s) { return ticker_to_key(ticker_name(s).c_str()); }

    // ITCH stock_locate for symbol index s (locates start at 1).
    static uint16_t locate_of(size_t s) { return static_cast<uint16_t>(s + 1); }

    std::vector<uint64_t> symbol_keys() const {
        std::vector<uint64_t> k;
        for (auto& s : symbols_) k.push_back(s.key);
        return k;
    }

    std::vector<uint16_t> symbol_locates() const {
        std::vector<uint16_t> k;
        for (auto& s : symbols_) k.push_back(s.locate);
        return k;
    }

    DecodedOrder next() {
        Symbol& sym = symbols_[symbol_dist_(rng_)];

        int roll = std::uniform_int_distribution<int>(0, 99)(rng_);
        enum { ADD, EXEC, CANCEL, DEL, REPL } kind;
        int c = cfg_.pct_add;
        if (roll < c) kind = ADD;
        else if (roll < (c += cfg_.pct_execute)) kind = EXEC;
        else if (roll < (c += cfg_.pct_cancel)) kind = CANCEL;
        else if (roll < (c += cfg_.pct_delete)) kind = DEL;
        else kind = REPL;

        if (sym.live.empty()) kind = ADD;
        if (kind == ADD && sym.live.size() >= cfg_.max_live_per_symbol) kind = DEL;
        if (kind == CANCEL && orders_[sym.live[pick_peek(sym)]].shares < 2) kind = DEL;

        DecodedOrder m{};
        m.stock_locate = sym.locate;

        switch (kind) {
            case ADD: {
                char side = coin() ? 'B' : 'S';
                uint32_t price = draw_price(sym, side);
                uint32_t shares = draw_shares();
                uint64_t ref = next_ref_++;
                add_live(sym, ref, side, price, shares);
                m.type = DecodedOrder::Type::Add;
                m.ticker_key = sym.key;  // only Add carries the symbol on the wire
                m.order_ref = ref;
                m.side = side;
                m.price = price;
                m.shares = shares;
                break;
            }
            case EXEC: {
                size_t i = pick(sym);
                uint64_t ref = sym.live[i];
                Live& lo = orders_[ref];
                // Half full fills, half partial fills (when possible).
                uint32_t shares = lo.shares;
                if (lo.shares > 1 && coin())
                    shares = std::uniform_int_distribution<uint32_t>(1, lo.shares - 1)(rng_);
                m.type = DecodedOrder::Type::Execute;
                m.order_ref = ref;
                m.side = lo.side;
                m.price = lo.price;
                m.shares = shares;
                lo.shares -= shares;
                if (lo.shares == 0) {
                    stats_.full_fills++;
                    remove_live(sym, i);
                } else {
                    stats_.partial_fills++;
                }
                break;
            }
            case CANCEL: {
                // Partial cancel: always leaves at least one share resting.
                size_t i = pick_peeked();
                uint64_t ref = sym.live[i];
                Live& lo = orders_[ref];
                uint32_t shares = std::uniform_int_distribution<uint32_t>(1, lo.shares - 1)(rng_);
                m.type = DecodedOrder::Type::Cancel;
                m.order_ref = ref;
                m.side = lo.side;
                m.price = lo.price;
                m.shares = shares;
                lo.shares -= shares;
                stats_.partial_cancels++;
                break;
            }
            case DEL: {
                size_t i = pick(sym);
                uint64_t ref = sym.live[i];
                const Live& lo = orders_[ref];
                m.type = DecodedOrder::Type::Delete;
                m.order_ref = ref;
                m.side = lo.side;
                m.price = lo.price;
                m.shares = lo.shares;
                remove_live(sym, i);
                break;
            }
            case REPL: {
                size_t i = pick(sym);
                uint64_t ref = sym.live[i];
                Live old = orders_[ref];
                remove_live(sym, i);
                // 1 in 4 replaces keep the price (size change only).
                uint32_t price = (std::uniform_int_distribution<int>(0, 3)(rng_) == 0)
                                     ? old.price : draw_price(sym, old.side);
                (price == old.price ? stats_.replace_same_price : stats_.replace_new_price)++;
                uint32_t shares = draw_shares();
                uint64_t new_ref = next_ref_++;
                add_live(sym, new_ref, old.side, price, shares);
                m.type = DecodedOrder::Type::Replace;
                m.order_ref = ref;
                m.new_order_ref = new_ref;
                m.side = old.side;
                m.price = price;
                m.shares = shares;
                break;
            }
        }
        return m;
    }

    std::vector<DecodedOrder> generate(size_t n) {
        std::vector<DecodedOrder> out;
        out.reserve(n);
        for (size_t i = 0; i < n; i++) out.push_back(next());
        return out;
    }

    size_t live_orders() const { return orders_.size(); }

    // How often each edge case was produced (so tests can prove coverage).
    struct Stats {
        size_t partial_fills = 0, full_fills = 0, partial_cancels = 0;
        size_t replace_same_price = 0, replace_new_price = 0;
    };
    const Stats& stats() const { return stats_; }

private:
    struct Live {
        char side;
        uint32_t price;
        uint32_t shares;
    };
    struct Symbol {
        uint64_t key = 0;
        uint16_t locate = 0;
        uint32_t mid = 0;
        std::vector<uint64_t> live;  // refs, for O(1) uniform pick
    };

    Config cfg_;
    std::mt19937_64 rng_;
    std::discrete_distribution<size_t> symbol_dist_;
    std::vector<Symbol> symbols_;
    std::unordered_map<uint64_t, Live> orders_;
    uint64_t next_ref_ = 1;
    Stats stats_;

    bool coin() { return (rng_() & 1) != 0; }

    uint32_t draw_shares() {
        return std::uniform_int_distribution<uint32_t>(1, cfg_.max_shares)(rng_);
    }

    uint32_t draw_price(const Symbol& sym, char side) {
        uint32_t k = static_cast<uint32_t>(std::geometric_distribution<int>(cfg_.p_depth)(rng_));
        if (k > cfg_.max_depth) k = cfg_.max_depth;
        uint32_t off = (k + 1) * cfg_.tick;
        return side == 'B' ? sym.mid - off : sym.mid + off;
    }

    size_t pick(const Symbol& sym) {
        return std::uniform_int_distribution<size_t>(0, sym.live.size() - 1)(rng_);
    }

    // CANCEL needs to inspect its target before deciding; pick once, reuse.
    size_t peeked_ = 0;
    size_t pick_peek(const Symbol& sym) { return peeked_ = pick(sym); }
    size_t pick_peeked() const { return peeked_; }

    void add_live(Symbol& sym, uint64_t ref, char side, uint32_t price, uint32_t shares) {
        orders_[ref] = {side, price, shares};
        sym.live.push_back(ref);
    }

    void remove_live(Symbol& sym, size_t i) {
        orders_.erase(sym.live[i]);
        sym.live[i] = sym.live.back();
        sym.live.pop_back();
    }
};
