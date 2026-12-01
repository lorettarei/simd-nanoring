// Multi-threaded tests: BroadcastJournal, SpscQueue, and sharded pipelines.
// Intended to also run under ThreadSanitizer, so sizes are kept moderate.

#include "broadcast_journal.h"
#include "order_flow_generator.h"
#include "pipeline.h"
#include "routed_pipeline.h"
#include "spsc_queue.h"
#include "test_util.h"

#include <atomic>
#include <memory>
#include <set>
#include <thread>
#include <vector>

namespace {
struct Item {
    uint64_t seq;
    uint64_t check;  // seq * constant: catches torn or stale slot contents
};
constexpr uint64_t K = 0x9E3779B97F4A7C15ULL;
}  // namespace

// ------------------------------------------------------------------
// BroadcastJournal
// ------------------------------------------------------------------

TEST(journal_try_publish_reports_full_ring) {
    auto j = std::make_unique<BroadcastJournal<64>>();
    j->set_consumer_count(1);  // consumer registered but never reads
    for (uint64_t i = 0; i < 64; i++) CHECK(j->try_publish(i, Item{i, i * K}));
    CHECK(!j->try_publish(64, Item{64, 64 * K}));  // would overwrite slot 0
    j->report_consumer_progress(0, 1);
    CHECK(j->try_publish(64, Item{64, 64 * K}));
    CHECK(!j->try_publish(65, Item{65, 65 * K}));
}

// Every consumer must see every message exactly once, in order, with intact
// contents — across many wrap-arounds of a tiny ring, with backpressure.
static void journal_lossless(int consumers, size_t n, size_t batch) {
    auto j = std::make_unique<BroadcastJournal<64>>();
    j->set_consumer_count(consumers);
    std::atomic<bool> done{false};
    std::vector<size_t> seen(consumers, 0);
    std::vector<int> errors(consumers, 0);

    std::vector<std::thread> ts;
    for (int c = 0; c < consumers; c++) {
        ts.emplace_back([&, c] {
            size_t seq = 0;
            while (true) {
                size_t pub = j->get_published_index();
                if (seq >= pub) {
                    if (done.load(std::memory_order_acquire) && seq >= j->get_published_index()) break;
                    cpu_pause();
                    continue;
                }
                for (; seq < pub; seq++) {
                    const Item& it = j->get_payload<Item>(seq);
                    if (it.seq != seq || it.check != seq * K) errors[c]++;
                }
                j->report_consumer_progress(c, seq);
            }
            seen[c] = seq;
        });
    }
    for (size_t i = 0; i < n; i++) {
        while (!j->can_publish(i)) cpu_pause();
        j->publish_payload(i, Item{i, i * K});
        if ((i + 1) % batch == 0 || i == n - 1) j->publish_fence(i + 1);
    }
    done.store(true, std::memory_order_release);
    for (auto& t : ts) t.join();
    for (int c = 0; c < consumers; c++) {
        CHECK_EQ(seen[c], n);
        CHECK_EQ(errors[c], 0);
    }
}

TEST(journal_one_consumer_unbatched) { journal_lossless(1, 200000, 1); }
TEST(journal_three_consumers_batched) { journal_lossless(3, 200000, 16); }
TEST(journal_batch_not_dividing_ring) { journal_lossless(2, 100003, 7); }

// ------------------------------------------------------------------
// SpscQueue
// ------------------------------------------------------------------

TEST(spsc_full_and_empty) {
    auto q = std::make_unique<SpscQueue<8>>();
    Item it{};
    CHECK(!q->try_pop(it));
    for (uint64_t i = 0; i < 8; i++) CHECK(q->try_push(Item{i, i * K}));
    CHECK(!q->try_push(Item{8, 8 * K}));
    CHECK_EQ(q->available(), 8u);
    CHECK(q->try_pop(it));
    CHECK_EQ(it.seq, 0u);
    CHECK(q->try_push(Item{8, 8 * K}));
}

TEST(spsc_ordered_lossless_transfer) {
    auto q = std::make_unique<SpscQueue<64>>();
    const uint64_t n = 300000;
    uint64_t bad = 0, got = 0;
    std::thread consumer([&] {
        Item it{};
        while (got < n) {
            if (!q->try_pop(it)) { cpu_pause(); continue; }
            if (it.seq != got || it.check != got * K) bad++;
            got++;
        }
    });
    for (uint64_t i = 0; i < n; i++) q->push(Item{i, i * K});
    consumer.join();
    CHECK_EQ(got, n);
    CHECK_EQ(bad, 0u);
}

// ------------------------------------------------------------------
// Sharding consistency: N-thread pipelines == single-threaded manager
// ------------------------------------------------------------------

namespace {
bool same_book(const OrderBook& a, const OrderBook& b) {
    for (char side : {'B', 'S'}) {
        auto x = a.levels(side), y = b.levels(side);
        if (x.size() != y.size()) return false;
        for (size_t i = 0; i < x.size(); i++)
            if (x[i].price != y[i].price || x[i].total_shares != y[i].total_shares ||
                x[i].order_count != y[i].order_count)
                return false;
    }
    return a.live_order_count() == b.live_order_count() && a.best_bid() == b.best_bid() &&
           a.best_ask() == b.best_ask();
}

struct Fixture {
    std::vector<DecodedOrder> orders;
    std::vector<uint64_t> symbols;
    std::unique_ptr<ShardedBookManager> single;

    Fixture() {
        OrderFlowGenerator::Config cfg;
        cfg.seed = 11;
        cfg.num_symbols = 37;  // not a multiple of any thread count
        OrderFlowGenerator gen(cfg);
        orders = gen.generate(150000);
        symbols = gen.symbol_keys();
        single = std::make_unique<ShardedBookManager>();
        for (auto& m : orders) single->apply(m);
    }
};

const Fixture& fixture() {
    static Fixture f;
    return f;
}

// Every symbol is owned by exactly one shard and equals the single-threaded book.
void check_shards(const std::vector<ShardedBookManager>& shards) {
    const Fixture& f = fixture();
    std::set<uint64_t> owned;
    size_t total = 0;
    for (auto& sh : shards) {
        total += sh.total_messages();
        sh.for_each_book([&](uint64_t key, const OrderBook& book) {
            if (!owned.insert(key).second) FAIL_MSG("symbol owned by two shards");
            const OrderBook* ref = f.single->get_book(key);
            CHECK(ref != nullptr);
            if (!same_book(book, *ref)) FAIL_MSG("shard book differs from single-threaded book");
        });
    }
    CHECK_EQ(owned.size(), f.symbols.size());
    CHECK_EQ(total, f.orders.size());
}
}  // namespace

// Symbols must spread across shards. Two key families: generator symbols
// (differ only in trailing bytes) and real-looking tickers sharing prefixes.
TEST(shard_for_spreads_symbols) {
    std::vector<uint64_t> gen_keys;
    for (size_t i = 0; i < 64; i++) gen_keys.push_back(OrderFlowGenerator::make_ticker_key(i));
    std::vector<uint64_t> real_keys;
    for (const char* t : {"GOOG    ", "GOOGL   ", "BRK.A   ", "BRK.B   ", "SPY     ", "SPYG    ",
                          "SPYV    ", "SPYD    ", "QQQ     ", "QQQM    ", "QQQJ    ", "TSLA    ",
                          "TSLL    ", "TSLQ    ", "NVDA    ", "NVDL    "})
        real_keys.push_back(ticker_to_key(t));
    // Catch pathological piling (the old hash sent all 64 generator symbols to
    // one shard), not ordinary randomness: no shard may hold more than ~2x
    // its fair share, and with 64 keys no shard may be empty.
    for (const auto* keys : {&gen_keys, &real_keys}) {
        for (size_t n : {2, 4, 8}) {
            std::vector<size_t> per(n, 0);
            for (uint64_t k : *keys) per[shard_for(k, n)]++;
            size_t fair = keys->size() / n;
            for (size_t c : per) {
                if (c > 2 * fair + 1) FAIL_MSG(n << " shards: one shard got " << c << " of " << keys->size());
                if (keys == &gen_keys && c == 0) FAIL_MSG(n << " shards: a shard got no symbols");
            }
        }
    }
}

TEST(broadcast_pipeline_matches_single_thread) {
    const Fixture& f = fixture();
    for (size_t threads : {1, 2, 3, 4, 8}) {
        Pipeline::Config cfg;
        cfg.num_book_threads = threads;
        cfg.measure_latency = false;
        cfg.keep_books = true;
        auto r = Pipeline(cfg).run(f.orders.data(), f.orders.size());
        CHECK_EQ(r.books.size(), threads);
        check_shards(r.books);
    }
}

TEST(routed_pipeline_matches_single_thread) {
    const Fixture& f = fixture();
    for (size_t threads : {1, 2, 3, 4, 8}) {
        RoutedPipeline::Config cfg;
        cfg.num_book_threads = threads;
        cfg.measure_latency = false;
        cfg.keep_books = true;
        auto r = RoutedPipeline(cfg).run(f.orders.data(), f.orders.size());
        CHECK_EQ(r.books.size(), threads);
        check_shards(r.books);
    }
}

int main(int argc, char** argv) { return run_tests(argc, argv); }
