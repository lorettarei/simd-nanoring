#include <iostream>
#include <fstream>
#include <vector>
#include <chrono>
#include <cstring>
#include <iomanip>
#include <algorithm>
#include <numeric>
#include <random>
#include <thread>
#include <memory>
#include <sstream>
#include <cstdlib>
#include <atomic>

#include "itch_messages.h"
#include "simd_decoder.h"
#include "broadcast_journal.h"
#include "order_book.h"
#include "pipeline.h"
#include "routed_pipeline.h"
#include "bench_harness.h"
#include "order_flow_generator.h"
#include "itch_codec.h"
#include "mapped_file.h"
#include <unordered_map>

// ============================================================
// DATA GENERATION
// ============================================================

struct TestData {
    std::vector<DecodedOrder> orders;          // valid order flow (see OrderFlowGenerator)
    std::vector<ItchAddOrder> raw_add_orders;  // decode-benchmark input, one per order
};

static OrderFlowGenerator::Config g_flow_cfg;  // defaults: 64 symbols, ITCH-like mix

// Raw wire-format Add Orders for the decode benchmark (big-endian fields).
static void build_raw_adds(TestData& data) {
    size_t num_messages = data.orders.size();
    data.raw_add_orders.resize(num_messages);
    for (size_t i = 0; i < num_messages; i++) {
        const DecodedOrder& o = data.orders[i];
        ItchAddOrder& raw = data.raw_add_orders[i];
        raw = {};
        raw.message_type = 'A';
        raw.order_ref_num = __builtin_bswap64(o.order_ref);
        raw.buy_sell_indicator = o.side;
        raw.shares = __builtin_bswap32(o.shares);
        std::memcpy(raw.stock, &o.ticker_key, 8);
        raw.price = __builtin_bswap32(o.price);
        raw.stock_locate = __builtin_bswap16(o.stock_locate);
    }
}

TestData generate_test_data(size_t num_messages, uint64_t seed = 42) {
    TestData data;
    g_flow_cfg.seed = seed;
    OrderFlowGenerator gen(g_flow_cfg);
    data.orders = gen.generate(num_messages);
    build_raw_adds(data);
    return data;
}

// First `num_messages` book-affecting messages of a real ITCH file, parsed
// in chunks so only the needed prefix of a multi-GB file is touched.
TestData load_itch_prefix(const std::string& path, size_t num_messages) {
    struct Take {
        std::vector<DecodedOrder>* out;
        size_t want;
        void on_order(const DecodedOrder& o) {
            if (out->size() < want) out->push_back(o);
        }
        void on_stock_directory(uint16_t, const char*) {}
        void on_system_event(char, uint64_t) {}
    };
    TestData data;
    data.orders.reserve(num_messages);
    MappedFile file(path);
    Take take{&data.orders, num_messages};
    const size_t CHUNK = size_t(64) << 20;
    size_t off = 0;
    while (off < file.size() && data.orders.size() < num_messages) {
        size_t len = std::min(CHUNK, file.size() - off);
        bool last = off + len == file.size();
        size_t used = itch::parse(file.data() + off, len, take, nullptr, /*allow_partial_tail=*/!last);
        if (used == 0) throw std::runtime_error("ITCH message larger than chunk");
        off += used;
    }
    if (data.orders.size() < num_messages)
        std::cout << "  note: file has only " << data.orders.size() << " book messages\n";
    build_raw_adds(data);
    return data;
}

// ============================================================
// RESULT COLLECTION
// ============================================================
//
// benchmarks.md is the single source of truth for every number in the
// README. Each section below is emitted between
//   <!-- BENCH:<key>:BEGIN --> ... <!-- BENCH:<key>:END -->
// markers; tools/update_readme.py copies those blocks into README.md.

struct Options {
    int runs = 10;
    size_t messages = 20000000;
    std::string itch;  // if set, use the start of this real ITCH file instead of the generator
    std::string out =
#ifdef NANORING_SOURCE_DIR
        std::string(NANORING_SOURCE_DIR) + "/benchmarks.md";
#else
        "benchmarks.md";
#endif
};
static Options g_opt;

struct Row {
    std::string config;
    size_t messages;
    RunStats st;
    double ref_median_ms;   // 0 = no baseline for this row
    std::string extra;
};

struct Section {
    std::string key;
    std::string title;
    std::string baseline_desc;   // what the "vs baseline" column means
    std::vector<Row> rows;
};

static std::vector<Section> g_sections;

static Section& section(const std::string& key, const std::string& title,
                        const std::string& baseline_desc) {
    for (auto& s : g_sections)
        if (s.key == key) return s;
    g_sections.push_back({key, title, baseline_desc, {}});
    return g_sections.back();
}

static double median_of(const std::string& key, const std::string& config) {
    for (auto& s : g_sections)
        if (s.key == key)
            for (auto& r : s.rows)
                if (r.config == config) return r.st.median;
    return 0;
}

static void record(Section& sec, const std::string& config, size_t n,
                   const RunStats& st, double ref_median_ms = 0,
                   const std::string& extra = "") {
    sec.rows.push_back({config, n, st, ref_median_ms, extra});
    double mpps = (n / 1e6) / (st.median / 1000.0);
    std::cout << "  " << std::left << std::setw(36) << config << std::right
              << " | med " << std::fixed << std::setprecision(2) << std::setw(8) << st.median
              << " ms | min " << std::setw(8) << st.min
              << " ms | cv " << std::setw(5) << std::setprecision(1) << st.cv_pct() << "%"
              << " | " << std::setprecision(2) << std::setw(8) << mpps << " Mpps";
    if (ref_median_ms > 0)
        std::cout << " | " << std::setprecision(2) << ref_median_ms / st.median << "x";
    if (!extra.empty()) std::cout << " | " << extra;
    std::cout << "\n";
}

static void banner(const char* title) {
    std::cout << "\n" << std::string(70, '=') << "\n" << title << "\n"
              << std::string(70, '=') << "\n";
}

static std::vector<uint16_t> g_locates;  // symbol universe (stock_locates), filled in main()

// Keeps the optimizer from deleting benchmark loops whose result is unused.
static volatile size_t g_sink;

// ============================================================
// EXPERIMENT 1: DECODE THROUGHPUT + DATA LAYOUT
// ============================================================

void experiment_simd_decode(const TestData& data) {
    banner("EXPERIMENT 1: Decode + Data Layout (AoS vs SoA)");

    size_t n = data.raw_add_orders.size();
    std::vector<DecodedOrder> output(n);
    auto& dec = section("decode", "Decode Throughput (Add Order, AoS → AoS)",
                        "time ratio vs. scalar decode");

    auto scalar = measure(g_opt.runs, [&] {
        auto start = BenchClock::now();
        for (size_t i = 0; i < n; i++) {
            output[i].type = DecodedOrder::Type::Add;
            output[i].side = data.raw_add_orders[i].buy_sell_indicator;
            uint64_t tk = 0;
            std::memcpy(&tk, data.raw_add_orders[i].stock, 8);
            output[i].ticker_key = tk;
            uint32_t p;
            std::memcpy(&p, &data.raw_add_orders[i].price, 4);
            output[i].price = __builtin_bswap32(p);
            uint32_t s;
            std::memcpy(&s, &data.raw_add_orders[i].shares, 4);
            output[i].shares = __builtin_bswap32(s);
            uint64_t r;
            std::memcpy(&r, &data.raw_add_orders[i].order_ref_num, 8);
            output[i].order_ref = __builtin_bswap64(r);
        }
        auto end = BenchClock::now();
        g_sink = output[n - 1].price;
        return elapsed_ms(start, end);
    });
    record(dec, "Scalar (sequential field extraction)", n, scalar, scalar.median);

    size_t decoded = 0;
    auto simd = measure(g_opt.runs, [&] {
        auto start = BenchClock::now();
        decoded = SimdDecoder::decode_add_orders_simd(data.raw_add_orders.data(), n, output.data());
        auto end = BenchClock::now();
        return elapsed_ms(start, end);
    });
    record(dec, "SIMD vectorized (4-wide batch)", n, simd, scalar.median,
           "decoded=" + std::to_string(decoded));

    // Downstream filter: "find all orders for the busiest symbol priced above
    // that symbol's median" (works the same on synthetic and real data).
    uint64_t target_ticker = 0;
    uint32_t price_threshold = 0;
    {
        std::unordered_map<uint64_t, size_t> freq;
        for (size_t i = 0; i < n; i++)
            if (output[i].ticker_key) freq[output[i].ticker_key]++;
        size_t best = 0;
        for (auto& [k, c] : freq)
            if (c > best || (c == best && k < target_ticker)) best = c, target_ticker = k;
        std::vector<uint32_t> prices;
        for (size_t i = 0; i < n; i++)
            if (output[i].ticker_key == target_ticker) prices.push_back(output[i].price);
        if (!prices.empty()) {
            std::nth_element(prices.begin(), prices.begin() + prices.size() / 2, prices.end());
            price_threshold = prices[prices.size() / 2];
        }
    }
    auto& lay = section("layout", "Data Layout: AoS vs SoA (downstream filter)",
                        "time ratio vs. AoS scan");

    size_t matches = 0;
    auto aos = measure(g_opt.runs, [&] {
        auto start = BenchClock::now();
        size_t m = 0;
        for (size_t i = 0; i < n; i++)
            if (output[i].ticker_key == target_ticker && output[i].price > price_threshold) m++;
        auto end = BenchClock::now();
        matches = m;
        return elapsed_ms(start, end);
    });
    record(lay, "AoS scan (stride-48 per field)", n, aos, aos.median,
           "matches=" + std::to_string(matches));

    std::vector<uint64_t> soa_tickers(n);
    std::vector<uint32_t> soa_prices(n);
    for (size_t i = 0; i < n; i++) {
        soa_tickers[i] = output[i].ticker_key;
        soa_prices[i] = output[i].price;
    }

    auto soa_scalar = measure(g_opt.runs, [&] {
        auto start = BenchClock::now();
        size_t m = 0;
        for (size_t i = 0; i < n; i++)
            if (soa_tickers[i] == target_ticker && soa_prices[i] > price_threshold) m++;
        auto end = BenchClock::now();
        matches = m;
        return elapsed_ms(start, end);
    });
    record(lay, "SoA scalar scan (contiguous fields)", n, soa_scalar, aos.median,
           "matches=" + std::to_string(matches));

    auto soa_simd = measure(g_opt.runs, [&] {
        auto start = BenchClock::now();
        size_t m = 0;
        size_t i = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
        uint64x2_t target_vec = vdupq_n_u64(target_ticker);
        uint32x4_t thresh_vec = vdupq_n_u32(price_threshold);
        for (; i + 4 <= n; i += 4) {
            uint64x2_t cmp01 = vceqq_u64(vld1q_u64(&soa_tickers[i]), target_vec);
            uint64x2_t cmp23 = vceqq_u64(vld1q_u64(&soa_tickers[i + 2]), target_vec);
            uint32x4_t price_cmp = vcgtq_u32(vld1q_u32(&soa_prices[i]), thresh_vec);
            uint32x4_t ticker_mask = vcombine_u32(vmovn_u64(cmp01), vmovn_u64(cmp23));
            uint32x4_t combined = vandq_u32(ticker_mask, price_cmp);
            m += (vgetq_lane_u32(combined, 0) ? 1 : 0);
            m += (vgetq_lane_u32(combined, 1) ? 1 : 0);
            m += (vgetq_lane_u32(combined, 2) ? 1 : 0);
            m += (vgetq_lane_u32(combined, 3) ? 1 : 0);
        }
#elif defined(__x86_64__) || defined(_M_X64)
        __m256i target_vec = _mm256_set1_epi64x(static_cast<long long>(target_ticker));
        __m128i thresh_vec = _mm_set1_epi32(static_cast<int>(price_threshold));
        for (; i + 4 <= n; i += 4) {
            __m256i tickers = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(&soa_tickers[i]));
            int tmask = _mm256_movemask_pd(_mm256_castsi256_pd(_mm256_cmpeq_epi64(tickers, target_vec)));
            __m128i prices = _mm_loadu_si128(reinterpret_cast<const __m128i*>(&soa_prices[i]));
            int pmask = _mm_movemask_ps(_mm_castsi128_ps(_mm_cmpgt_epi32(prices, thresh_vec)));
            m += static_cast<size_t>(__builtin_popcount(tmask & pmask));
        }
#endif
        for (; i < n; i++)
            if (soa_tickers[i] == target_ticker && soa_prices[i] > price_threshold) m++;
        auto end = BenchClock::now();
        matches = m;
        return elapsed_ms(start, end);
    });
    record(lay, "SoA SIMD scan (vectorized compare)", n, soa_simd, aos.median,
           "matches=" + std::to_string(matches));
}

// ============================================================
// EXPERIMENT 2: BROADCAST JOURNAL — NAIVE vs BATCHED PUBLISH
// Naive: one atomic store per message, consumer reloads the index each spin.
// Batched: write 64 payloads then one release store; consumer drains a
// locally cached published index before touching the atomic again.
// (Both use unconditional publish: this measures the ring, not backpressure.)
// ============================================================

template <bool Batched>
static double run_journal_once(const TestData& data, int num_consumers) {
    size_t n = data.orders.size();
    auto journal = std::make_unique<BroadcastJournal<131072>>();
    std::atomic<bool> done{false};
    std::vector<size_t> reads(num_consumers, 0);

    auto start = BenchClock::now();
    std::vector<std::thread> consumers;
    for (int c = 0; c < num_consumers; c++) {
        consumers.emplace_back([&, c]() {
            pin_to_core(c + 1);
            size_t local_seq = 0;
            size_t cached = 0;
            uint64_t checksum = 0;  // forces a real load of every payload
            while (true) {
                size_t pub;
                if (Batched) {
                    if (local_seq >= cached) cached = journal->get_published_index();
                    pub = cached;
                } else {
                    pub = journal->get_published_index();
                }
                if (local_seq >= pub) {
                    // Re-check after seeing `done` so we never exit with
                    // messages that were published just before the flag.
                    if (done.load(std::memory_order_acquire) &&
                        local_seq >= journal->get_published_index()) break;
                    cpu_pause();
                    continue;
                }
                while (local_seq < pub) {
                    checksum += journal->template get_payload<DecodedOrder>(local_seq).order_ref;
                    local_seq++;
                }
            }
            reads[c] = local_seq;
            g_sink = checksum;
        });
    }

    if (Batched) {
        static constexpr size_t BATCH = 64;
        for (size_t i = 0; i < n; i++) {
            journal->publish_payload(i, data.orders[i]);
            if ((i + 1) % BATCH == 0 || i == n - 1) journal->publish_fence(i + 1);
        }
    } else {
        for (size_t i = 0; i < n; i++) journal->publish(i, data.orders[i]);
    }
    done.store(true, std::memory_order_release);
    for (auto& t : consumers) t.join();
    auto end = BenchClock::now();

    for (size_t r : reads) g_sink = r;
    return elapsed_ms(start, end);
}

void experiment_journal(const TestData& data) {
    banner("EXPERIMENT 2: Broadcast Journal (Naive vs Batched Publish)");
    size_t n = data.orders.size();
    auto& sec = section("journal", "Broadcast Journal Scaling",
                        "time ratio vs. naive publish with the same consumer count");

    for (int c : {1, 2, 4, 8}) {
        auto st = measure(g_opt.runs, [&] { return run_journal_once<false>(data, c); });
        record(sec, "Naive (" + std::to_string(c) + " consumers)", n, st);
    }
    for (int c : {1, 2, 4, 8}) {
        auto st = measure(g_opt.runs, [&] { return run_journal_once<true>(data, c); });
        record(sec, "Batched-64 + cached (" + std::to_string(c) + " consumers)", n, st,
               median_of("journal", "Naive (" + std::to_string(c) + " consumers)"));
    }
}

// ============================================================
// EXPERIMENT 3: END-TO-END PIPELINE — BROADCAST vs ROUTED
// ============================================================

static std::string per_thread_str(const std::vector<size_t>& counts) {
    std::string s = "per_thread=[";
    for (size_t t = 0; t < counts.size(); t++) {
        if (t) s += ",";
        s += std::to_string(counts[t]);
    }
    return s + "]";
}

void experiment_pipeline(const TestData& data) {
    banner("EXPERIMENT 3: End-to-End Pipeline (Broadcast vs Routed)");
    size_t n = data.orders.size();

    auto& bc = section("pipeline", "End-to-End Pipeline (broadcast journal → sharded books)",
                       "speedup vs. 1 book thread; efficiency = speedup / threads");
    double base = 0;
    for (int t : {1, 2, 4, 8}) {
        std::vector<size_t> counts;
        auto st = measure(g_opt.runs, [&] {
            Pipeline::Config cfg;
            cfg.num_book_threads = t;
            cfg.measure_latency = false;
            cfg.locates = &g_locates;
            Pipeline p(cfg);
            auto r = p.run(data.orders.data(), n);
            counts = r.thread_message_counts;
            return r.total_time_ms;
        });
        if (t == 1) base = st.median;
        int eff = static_cast<int>(std::lround(100.0 * base / st.median / t));
        record(bc, std::to_string(t) + " book thread(s)", n, st, base,
               "efficiency=" + std::to_string(eff) + "% " + per_thread_str(counts));
    }

    auto& rt = section("routed", "Broadcast vs Routed Pipeline",
                       "time ratio vs. broadcast pipeline with the same thread count (<1 = routed is slower)");
    for (int t : {1, 2, 4, 8}) {
        std::vector<size_t> counts;
        auto st = measure(g_opt.runs, [&] {
            RoutedPipeline::Config cfg;
            cfg.num_book_threads = t;
            cfg.measure_latency = false;
            cfg.locates = &g_locates;
            RoutedPipeline p(cfg);
            auto r = p.run(data.orders.data(), n);
            counts = r.thread_message_counts;
            return r.total_time_ms;
        });
        record(rt, "Routed (" + std::to_string(t) + " threads)", n, st,
               median_of("pipeline", std::to_string(t) + " book thread(s)"),
               per_thread_str(counts));
    }
}

// ============================================================
// EXPERIMENT 4: ORDER BOOK COMPUTATION THROUGHPUT
// ============================================================

void experiment_book_throughput(const TestData& data) {
    banner("EXPERIMENT 4: Order Book Computation Throughput");
    size_t n = data.orders.size();
    auto& sec = section("book", "Order Book Computation (no journal, pre-partitioned input)",
                        "time ratio vs. one manager on one thread");

    std::string extra;
    auto sharded = measure(g_opt.runs, [&] {
        auto mgr = std::make_unique<ShardedBookManager>();
        for (uint16_t l : g_locates) mgr->register_symbol(l);
        auto start = BenchClock::now();
        for (size_t i = 0; i < n; i++) mgr->apply(data.orders[i]);
        auto end = BenchClock::now();
        extra = "symbols=" + std::to_string(mgr->symbol_count());
        return elapsed_ms(start, end);
    });
    record(sec, "1 manager, 1 thread (sequential)", n, sharded, sharded.median, extra);

    for (int num_shards : {2, 4, 8}) {
        std::vector<std::vector<DecodedOrder>> partitions(num_shards);
        for (size_t i = 0; i < n; i++) {
            partitions[shard_for(data.orders[i].stock_locate, num_shards)].push_back(data.orders[i]);
        }
        std::vector<std::vector<uint16_t>> part_symbols(num_shards);
        for (int sh = 0; sh < num_shards; sh++)
            part_symbols[sh] = unique_locates(partitions[sh].data(), partitions[sh].size());
        auto st = measure(g_opt.runs, [&] {
            std::vector<ShardedBookManager> managers(num_shards);
            for (int sh = 0; sh < num_shards; sh++)
                for (uint16_t l : part_symbols[sh]) managers[sh].register_symbol(l);
            auto start = BenchClock::now();
            std::vector<std::thread> threads;
            for (int s = 0; s < num_shards; s++) {
                threads.emplace_back([&, s]() {
                    pin_to_core(s);
                    for (auto& order : partitions[s]) managers[s].apply(order);
                });
            }
            for (auto& t : threads) t.join();
            auto end = BenchClock::now();
            size_t total = 0;
            for (auto& m : managers) total += m.total_messages();
            extra = "total_processed=" + std::to_string(total);
            return elapsed_ms(start, end);
        });
        record(sec, "Parallel sharded (" + std::to_string(num_shards) + " threads)", n, st,
               sharded.median, extra);
    }
}

// ============================================================
// EXPERIMENT 5: JOURNAL TRANSIT LATENCY
// Timestamp at publish, timestamp at consume, per message.
// ============================================================

struct LatencyRun { double p50, p90, p99, p999, max; };
static std::vector<LatencyRun> g_latency_runs;
static double g_clock_res_ns = 0;
static size_t g_latency_samples = 0;

static LatencyRun run_latency_once(const TestData& data, size_t n) {
    auto journal = std::make_unique<BroadcastJournal<131072>>();
    std::atomic<bool> done{false};
    std::vector<int64_t> publish_times(n), consume_times(n);

    std::thread consumer([&]() {
        pin_to_core(1);
        size_t local_seq = 0;
        uint64_t checksum = 0;
        while (true) {
            size_t pub = journal->get_published_index();
            if (local_seq >= pub) {
                if (done.load(std::memory_order_acquire) &&
                    local_seq >= journal->get_published_index()) break;
                cpu_pause();
                continue;
            }
            while (local_seq < pub) {
                consume_times[local_seq] = BenchClock::now().time_since_epoch().count();
                checksum += journal->get_payload<DecodedOrder>(local_seq).order_ref;
                local_seq++;
            }
        }
        g_sink = checksum;
    });

    for (size_t i = 0; i < n; i++) {
        publish_times[i] = BenchClock::now().time_since_epoch().count();
        journal->publish(i, data.orders[i]);
    }
    done.store(true, std::memory_order_release);
    consumer.join();

    // steady_clock ticks → ns
    constexpr double tick_ns = 1e9 * BenchClock::period::num / BenchClock::period::den;
    std::vector<double> lat;
    lat.reserve(n);
    for (size_t i = 0; i < n; i++)
        lat.push_back(static_cast<double>(consume_times[i] - publish_times[i]) * tick_ns);
    std::sort(lat.begin(), lat.end());
    g_latency_samples = lat.size();
    auto pct = [&](double p) {
        size_t idx = std::min(lat.size() - 1, static_cast<size_t>(p * lat.size()));
        return lat[idx];
    };
    return {pct(0.50), pct(0.90), pct(0.99), pct(0.999), lat.back()};
}

void experiment_latency(const TestData& data) {
    banner("EXPERIMENT 5: Journal Transit Latency (producer publish → consumer read)");
    size_t n = std::min(data.orders.size(), size_t(2000000));
    g_clock_res_ns = observed_clock_resolution_ns();
    std::cout << "  Clock resolution (observed): " << std::fixed << std::setprecision(2)
              << g_clock_res_ns << " ns\n";

    (void)run_latency_once(data, n);  // warm-up
    for (int r = 0; r < g_opt.runs; r++) g_latency_runs.push_back(run_latency_once(data, n));

    auto col = [&](double LatencyRun::*f) {
        std::vector<double> v;
        for (auto& r : g_latency_runs) v.push_back(r.*f);
        return summarize(v);
    };
    const char* names[] = {"P50", "P90", "P99", "P99.9", "Max"};
    double LatencyRun::*fields[] = {&LatencyRun::p50, &LatencyRun::p90, &LatencyRun::p99,
                                    &LatencyRun::p999, &LatencyRun::max};
    for (int i = 0; i < 5; i++) {
        auto s = col(fields[i]);
        std::cout << "  " << std::left << std::setw(6) << names[i] << std::right
                  << " median " << std::setw(9) << std::setprecision(0) << s.median
                  << " ns  (min " << s.min << ", max " << s.max << ")\n";
    }
}

// ============================================================
// RESULTS OUTPUT
// ============================================================

static std::string fmt(double v, int prec) {
    std::ostringstream o;
    o << std::fixed << std::setprecision(prec) << v;
    return o.str();
}

static std::string commas(double v) {
    std::string s = fmt(v, 0);
    int insert = static_cast<int>(s.size()) - 3;
    while (insert > 0) {
        s.insert(static_cast<size_t>(insert), ",");
        insert -= 3;
    }
    return s;
}

// Large throughputs get thousands separators; small ones keep two decimals.
static std::string fmt_mpps(double mpps) {
    return mpps >= 1000 ? commas(mpps) : fmt(mpps, 2);
}

static std::string platform_string() {
    std::string s = cpu_brand();
    std::string topo = core_topology();
    if (!topo.empty()) s += " (" + topo + ")";
#if defined(__aarch64__)
    s += ", ARM64 NEON";
#elif defined(__x86_64__)
    s += ", x86-64 AVX2";
#endif
#if defined(__APPLE__)
    s += ", macOS";
#elif defined(__linux__)
    s += ", Linux";
#endif
    return s;
}

static std::string compiler_string() {
#if defined(__clang__)
    return "Clang " + std::to_string(__clang_major__) + "." + std::to_string(__clang_minor__);
#elif defined(__GNUC__)
    return "GCC " + std::to_string(__GNUC__) + "." + std::to_string(__GNUC_MINOR__);
#else
    return "unknown";
#endif
}

bool write_results_markdown() {
    std::ofstream f(g_opt.out, std::ios::trunc);
    if (!f.is_open()) {
        std::cerr << "Error: cannot write " << g_opt.out << "\n";
        return false;
    }

    f << "# SIMD NanoRing: Performance Benchmarks\n\n";
    f << "> Generated by `run_experiments`. Do not edit by hand — "
         "README tables are copied from this file by `tools/update_readme.py`.\n\n";

    f << "<!-- BENCH:env:BEGIN -->\n";
    f << "**Platform:** " << platform_string() << "  \n";
    f << "**Compiler:** " << compiler_string() << ", `-O3 -march=native`  \n";
    if (!g_opt.itch.empty()) {
        std::string base = g_opt.itch.substr(g_opt.itch.find_last_of('/') + 1);
        f << "**Workload:** first " << commas(static_cast<double>(g_opt.messages))
          << " book-affecting messages of ITCH 5.0 file `" << base << "`, "
          << g_locates.size() << " symbols  \n";
    } else
    f << "**Workload:** " << commas(static_cast<double>(g_opt.messages))
      << " synthetic messages from `OrderFlowGenerator` (valid flow: every Execute / Delete / Replace "
         "hits a live order), " << g_flow_cfg.num_symbols << " symbols, " << g_flow_cfg.pct_add << "% Add / "
      << g_flow_cfg.pct_execute << "% Execute / " << g_flow_cfg.pct_cancel << "% Cancel / "
      << g_flow_cfg.pct_delete << "% Delete / "
      << g_flow_cfg.pct_replace << "% Replace  \n";
    f << "**Method:** each configuration runs once as a discarded warm-up, then "
      << g_opt.runs << " timed runs. Throughput is computed from the **median** time. "
      << "CV = stddev / mean.  \n";
#if defined(__APPLE__)
    f << "**Caveat:** macOS cannot pin threads to cores, and this CPU mixes performance "
         "and efficiency cores, so multi-threaded rows may include threads scheduled on E-cores.\n";
#endif
    f << "<!-- BENCH:env:END -->\n\n";

    for (const auto& sec : g_sections) {
        f << "## " << sec.title << "\n\n";
        f << "<!-- BENCH:" << sec.key << ":BEGIN -->\n";
        f << "| Configuration | Median (ms) | Min (ms) | CV | Throughput (Mpps) | vs baseline | Notes |\n";
        f << "| :--- | ---: | ---: | ---: | ---: | ---: | :--- |\n";
        for (const auto& r : sec.rows) {
            double mpps = (r.messages / 1e6) / (r.st.median / 1000.0);
            f << "| " << r.config << " | " << fmt(r.st.median, 2) << " | " << fmt(r.st.min, 2)
              << " | " << fmt(r.st.cv_pct(), 1) << "% | " << fmt_mpps(mpps)
              << " | " << (r.ref_median_ms > 0 ? fmt(r.ref_median_ms / r.st.median, 2) + "x" : "—")
              << " | " << r.extra << " |\n";
        }
        f << "\n*vs baseline: " << sec.baseline_desc << ".*\n";
        f << "<!-- BENCH:" << sec.key << ":END -->\n\n";
    }

    if (!g_latency_runs.empty()) {
        f << "## Journal Transit Latency (producer publish → consumer read)\n\n";
        f << "<!-- BENCH:latency:BEGIN -->\n";
        f << "| Percentile | Median of runs (ns) | Min (ns) | Max (ns) |\n";
        f << "| :--- | ---: | ---: | ---: |\n";
        const char* names[] = {"P50", "P90", "P99", "P99.9", "Max"};
        double LatencyRun::*fields[] = {&LatencyRun::p50, &LatencyRun::p90, &LatencyRun::p99,
                                        &LatencyRun::p999, &LatencyRun::max};
        for (int i = 0; i < 5; i++) {
            std::vector<double> v;
            for (auto& r : g_latency_runs) v.push_back(r.*fields[i]);
            auto s = summarize(v);
            f << "| " << names[i] << " | " << commas(s.median) << " | " << commas(s.min)
              << " | " << commas(s.max) << " |\n";
        }
        f << "\n*" << commas(static_cast<double>(g_latency_samples)) << " samples per run, "
          << g_opt.runs << " runs, 1 consumer, unbatched publish. "
          << "Observed clock resolution: **" << fmt(g_clock_res_ns, 2) << " ns**. "
          << "Any value within ~2 ticks of the resolution is timer quantization, not a "
             "real measurement; sub-tick latency needs `rdtsc`/`cntvct` (planned).*\n";
        f << "<!-- BENCH:latency:END -->\n";
    }

    std::cout << "\n[System] Results written to " << g_opt.out << "\n";
    return true;
}

// ============================================================
// MAIN
// ============================================================

static void usage(const char* argv0) {
    std::cerr << "usage: " << argv0 << " [--runs N] [--messages M] [--itch FILE] [--out PATH]\n"
              << "  --runs N       timed runs per configuration after 1 warm-up (default 10)\n"
              << "  --messages M   messages per run (default 20000000)\n"
              << "  --itch FILE    use the first M book messages of a real ITCH 5.0 file\n"
              << "  --out PATH     markdown output (default <repo>/benchmarks.md)\n";
}

int main(int argc, char* argv[]) {
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) { usage(argv[0]); std::exit(2); }
            return argv[++i];
        };
        if (a == "--runs") g_opt.runs = std::stoi(next());
        else if (a == "--messages") g_opt.messages = std::stoull(next());
        else if (a == "--out") g_opt.out = next();
        else if (a == "--itch") g_opt.itch = next();
        else { usage(argv[0]); return a == "-h" || a == "--help" ? 0 : 2; }
    }
    if (g_opt.runs < 1 || g_opt.messages < 1000) { usage(argv[0]); return 2; }

    std::cout << "SIMD NanoRing — Experiment Suite\n";
    std::cout << "Platform: " << platform_string() << "\n";
    std::cout << "Compiler: " << compiler_string() << "\n";
    std::cout << "Runs per config: 1 warm-up + " << g_opt.runs << " timed\n";

    TestData data;
    if (!g_opt.itch.empty()) {
        std::cout << "\nLoading " << g_opt.messages << " book messages from " << g_opt.itch << "...\n";
        try {
            data = load_itch_prefix(g_opt.itch, g_opt.messages);
        } catch (const std::exception& e) {
            std::cerr << "error: " << e.what() << "\n";
            return 1;
        }
        g_opt.messages = data.orders.size();
    } else {
        std::cout << "\nGenerating " << g_opt.messages << " test messages...\n";
        data = generate_test_data(g_opt.messages);
    }
    g_locates = unique_locates(data.orders.data(), data.orders.size());
    std::cout << "Symbols: " << g_locates.size() << "\n";

    experiment_simd_decode(data);
    experiment_journal(data);
    experiment_pipeline(data);
    experiment_book_throughput(data);
    experiment_latency(data);

    return write_results_markdown() ? 0 : 1;
}
