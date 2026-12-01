// Differential fuzz test: ShardedBookManager vs ReferenceMarket.
//
// For each scenario, a seeded OrderFlowGenerator stream is applied to both.
//   - after every message: BBO of the touched symbol must match
//   - every --full-every messages, and at the end: every price level of every
//     symbol (price, total shares, order count) and the live-order count
// Exits non-zero on the first mismatch and prints how to reproduce it.
//
// usage: fuzz_book [--messages N] [--seed S] [--full-every K] [--scenario NAME]
//   N is the total across all scenarios (default 4,000,000).

#include "order_book.h"
#include "order_flow_generator.h"
#include "reference_book.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace {

struct Scenario {
    const char* name;
    OrderFlowGenerator::Config cfg;
};

std::vector<Scenario> scenarios(uint64_t seed) {
    std::vector<Scenario> v;
    OrderFlowGenerator::Config base;
    base.seed = seed;

    // Typical: 64 symbols, ITCH-like mix, moderate depth.
    v.push_back({"typical", base});

    // Deep book: hundreds of distinct price levels per side.
    auto deep = base;
    deep.num_symbols = 4;
    deep.p_depth = 0.004;
    deep.max_depth = 2000;
    v.push_back({"deep", deep});

    // Crowded: one symbol, a handful of prices, tiny sizes -> many orders per
    // level, frequent level creation/removal, frequent full fills.
    auto crowded = base;
    crowded.num_symbols = 1;
    crowded.p_depth = 0.6;
    crowded.max_depth = 5;
    crowded.max_shares = 3;
    crowded.pct_add = 40;
    crowded.pct_execute = 30;
    crowded.pct_delete = 20;
    crowded.pct_replace = 10;
    v.push_back({"crowded", crowded});

    // Replace-heavy churn on a few symbols.
    auto churn = base;
    churn.num_symbols = 8;
    churn.pct_add = 30;
    churn.pct_execute = 10;
    churn.pct_delete = 20;
    churn.pct_replace = 40;
    churn.max_live_per_symbol = 500;
    v.push_back({"replace_churn", churn});
    return v;
}

std::string key_name(uint64_t key) {
    char buf[9] = {};
    std::memcpy(buf, &key, 8);
    return buf;
}

const char* type_name(DecodedOrder::Type t) {
    switch (t) {
        case DecodedOrder::Type::Add: return "Add";
        case DecodedOrder::Type::Execute: return "Execute";
        case DecodedOrder::Type::Delete: return "Delete";
        case DecodedOrder::Type::Replace: return "Replace";
    }
    return "?";
}

bool compare_levels(const char* scen, size_t i, uint64_t key, char side,
                    const std::vector<PriceLevel>& got, const std::vector<PriceLevel>& want) {
    size_t n = std::max(got.size(), want.size());
    for (size_t k = 0; k < n; k++) {
        bool ok = k < got.size() && k < want.size() && got[k].price == want[k].price &&
                  got[k].total_shares == want[k].total_shares &&
                  got[k].order_count == want[k].order_count;
        if (ok) continue;
        std::fprintf(stderr,
                     "[%s] msg #%zu: %s level %zu of symbol %s differs (fast depth %zu, ref depth %zu)\n",
                     scen, i, side == 'B' ? "bid" : "ask", k,
                     key_name(key).c_str(), got.size(), want.size());
        auto pr = [](const char* who, const std::vector<PriceLevel>& v, size_t k) {
            if (k < v.size())
                std::fprintf(stderr, "    %s: price=%u shares=%u orders=%u\n", who, v[k].price,
                             v[k].total_shares, v[k].order_count);
            else
                std::fprintf(stderr, "    %s: <none>\n", who);
        };
        pr("fast", got, k);
        pr("ref ", want, k);
        return false;
    }
    return true;
}

size_t g_max_depth = 0;  // deepest side seen at any full compare

bool full_compare(const char* scen, size_t i, const ShardedBookManager& fast,
                  const ReferenceMarket& ref) {
    for (auto& [key, rb] : ref.books()) {
        g_max_depth = std::max({g_max_depth, rb.levels('B').size(), rb.levels('S').size()});
        const OrderBook* fb = fast.get_book(key);
        if (!fb) {
            std::fprintf(stderr, "[%s] msg #%zu: fast book missing a symbol\n", scen, i);
            return false;
        }
        if (!compare_levels(scen, i, key, 'B', fb->levels('B'), rb.levels('B'))) return false;
        if (!compare_levels(scen, i, key, 'S', fb->levels('S'), rb.levels('S'))) return false;
        if (fb->live_order_count() != rb.live_order_count()) {
            std::fprintf(stderr, "[%s] msg #%zu: live orders fast=%zu ref=%zu\n", scen, i,
                         fb->live_order_count(), rb.live_order_count());
            return false;
        }
    }
    return true;
}

bool run(const Scenario& sc, size_t n, size_t full_every) {
    OrderFlowGenerator gen(sc.cfg);
    g_max_depth = 0;
    auto fast = std::make_unique<ShardedBookManager>();
    ReferenceMarket ref;

    auto t0 = std::chrono::steady_clock::now();
    for (size_t i = 0; i < n; i++) {
        DecodedOrder m = gen.next();
        fast->apply(m);
        ref.apply(m);

        const OrderBook* fb = fast->get_book(m.ticker_key);
        const ReferenceBook* rb = ref.get(m.ticker_key);
        if (!fb || fb->best_bid() != rb->best_bid() || fb->best_ask() != rb->best_ask()) {
            std::fprintf(stderr,
                         "[%s] msg #%zu (%s ref=%llu side=%c price=%u shares=%u): BBO mismatch\n"
                         "    fast bid=%u ask=%u | ref bid=%u ask=%u\n",
                         sc.name, i, type_name(m.type), (unsigned long long)m.order_ref, m.side,
                         m.price, m.shares, fb ? fb->best_bid() : 0, fb ? fb->best_ask() : 0,
                         rb->best_bid(), rb->best_ask());
            full_compare(sc.name, i, *fast, ref);
            return false;
        }
        if ((i + 1) % full_every == 0 && !full_compare(sc.name, i, *fast, ref)) return false;
    }
    if (!full_compare(sc.name, n, *fast, ref)) return false;

    double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    const auto& st = gen.stats();
    std::printf("  %-14s %10zu msgs  OK  %5.1fs | max depth %4zu | partial/full fills %zu/%zu | "
                "replace same/new price %zu/%zu\n",
                sc.name, n, s, g_max_depth, st.partial_fills, st.full_fills,
                st.replace_same_price, st.replace_new_price);
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    size_t total = 4000000;
    uint64_t seed = 1;
    size_t full_every = 10000;
    const char* only = nullptr;
    for (int i = 1; i < argc; i++) {
        auto next = [&]() -> const char* {
            if (i + 1 >= argc) { std::fprintf(stderr, "missing value for %s\n", argv[i]); std::exit(2); }
            return argv[++i];
        };
        if (!std::strcmp(argv[i], "--messages")) total = std::strtoull(next(), nullptr, 10);
        else if (!std::strcmp(argv[i], "--seed")) seed = std::strtoull(next(), nullptr, 10);
        else if (!std::strcmp(argv[i], "--full-every")) full_every = std::strtoull(next(), nullptr, 10);
        else if (!std::strcmp(argv[i], "--scenario")) only = next();
        else {
            std::fprintf(stderr, "usage: %s [--messages N] [--seed S] [--full-every K] [--scenario NAME]\n", argv[0]);
            return 2;
        }
    }

    auto all = scenarios(seed);
    size_t count = 0;
    for (auto& sc : all) count += !only || !std::strcmp(only, sc.name);
    if (count == 0) { std::fprintf(stderr, "unknown scenario\n"); return 2; }

    std::printf("fuzz_book: seed=%llu, %zu messages over %zu scenario(s), full compare every %zu\n",
                (unsigned long long)seed, total, count, full_every);
    for (auto& sc : all) {
        if (only && std::strcmp(only, sc.name)) continue;
        if (!run(sc, total / count, full_every)) {
            std::fprintf(stderr, "reproduce: fuzz_book --seed %llu --scenario %s --messages %zu\n",
                         (unsigned long long)seed, sc.name, total / count);
            return 1;
        }
    }
    std::printf("fuzz_book: all scenarios match the reference\n");
    return 0;
}
