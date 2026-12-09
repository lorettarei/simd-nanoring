// Replay a TotalView-ITCH 5.0 file: parse, build books, verify, and measure
// how evenly symbol sharding spreads the work.
//
// usage: itch_replay FILE [--verify] [--pipeline] [--shards 2,4,8] [--train-fraction F]
//                         [--markdown OUT] [--label TEXT]
//   --markdown writes the report as a <!-- BENCH:itch --> block for
//   tools/update_readme.py; --label describes the file in that report.
//
//   1. Parse only          — every message validated; parse throughput.
//   2. Parse + books       — one ShardedBookManager; book-build throughput.
//   3. --verify (slow)     — the reference book in lockstep:
//        * BBO of the touched symbol compared after every message
//        * all levels of all symbols compared every 1M messages and at the end
//        * every Execute / Cancel / Delete / Replace refers to a live order
//        * no book crossed (best bid > best ask) during market hours
//          (between System Events 'Q' and 'M'); locked books counted apart
//   4. Load balance        — per-shard message share under hash vs greedy
//        assignment; greedy is fit on the first F of the day's book messages
//        and scored on the rest (what a real system could do).
//   5. --pipeline          — the real multi-threaded pipeline end to end on
//        the file (producer parses the mmap'd bytes, N book threads), with
//        hash vs greedy shard maps; median of 5 runs each.
// Exit status is non-zero if verification finds any difference or violation.

#include "itch_codec.h"
#include "mapped_file.h"
#include "order_book.h"
#include "pipeline.h"
#include "shard_map.h"
#include "reference_book.h"

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
double secs(Clock::time_point a) { return std::chrono::duration<double>(Clock::now() - a).count(); }

struct Directory {
    std::vector<std::string> name = std::vector<std::string>(ShardMap::NUM_LOCATES);
    void set(uint16_t loc, const char* s) {
        std::string t(s, 8);
        while (!t.empty() && t.back() == ' ') t.pop_back();
        name[loc] = t;
    }
    std::string of(uint16_t loc) const {
        return name[loc].empty() ? "locate " + std::to_string(loc) : name[loc];
    }
};

// ---------- pass 1: parse only, plus per-symbol load ----------
struct ParseOnly {
    Directory dir;
    std::vector<uint64_t> load = std::vector<uint64_t>(ShardMap::NUM_LOCATES, 0);
    uint64_t book_msgs = 0;
    void on_order(const DecodedOrder& o) {
        load[o.stock_locate]++;
        book_msgs++;
    }
    void on_stock_directory(uint16_t loc, const char* s) { dir.set(loc, s); }
    void on_system_event(char, uint64_t) {}
};

// Split per-symbol load into the first `frac` of book messages and the rest.
struct SplitLoad {
    uint64_t cut;
    uint64_t seen = 0;
    std::vector<uint64_t> train = std::vector<uint64_t>(ShardMap::NUM_LOCATES, 0);
    std::vector<uint64_t> test = std::vector<uint64_t>(ShardMap::NUM_LOCATES, 0);
    explicit SplitLoad(uint64_t c) : cut(c) {}
    void on_order(const DecodedOrder& o) { (seen++ < cut ? train : test)[o.stock_locate]++; }
    void on_stock_directory(uint16_t, const char*) {}
    void on_system_event(char, uint64_t) {}
};

// ---------- pass 2: books (and optional verification) ----------
struct Replay {
    ShardedBookManager& fast;
    ReferenceMarket* ref;  // null unless --verify
    const Directory& dir;
    bool market_open = false;
    uint64_t n = 0;
    uint64_t crossed = 0, locked = 0, bbo_mismatch = 0, level_mismatch = 0;
    int examples = 0;

    Replay(ShardedBookManager& f, ReferenceMarket* r, const Directory& d) : fast(f), ref(r), dir(d) {}

    void on_stock_directory(uint16_t loc, const char*) { fast.register_symbol(loc); }
    void on_system_event(char c, uint64_t) {
        if (c == 'Q') market_open = true;
        if (c == 'M') market_open = false;
    }
    void on_order(const DecodedOrder& m) {
        fast.apply(m);
        n++;
        if (!ref) return;
        ref->apply(m);
        // Replace/Execute/... carry the order's locate, which is the book touched.
        uint16_t loc = m.stock_locate;
        const OrderBook* b = fast.get_book(loc);
        uint32_t bid = b ? b->best_bid() : 0, ask = b ? b->best_ask() : 0;
        if (bid != ref->best_bid(loc) || ask != ref->best_ask(loc)) {
            if (examples++ < 5)
                std::fprintf(stderr, "  BBO mismatch at message %llu (%s): fast %u/%u ref %u/%u\n",
                             (unsigned long long)n, dir.of(loc).c_str(), bid, ask, ref->best_bid(loc),
                             ref->best_ask(loc));
            bbo_mismatch++;
        }
        if (market_open && bid && ask && bid >= ask) {
            (bid > ask ? crossed : locked)++;
            if (bid > ask && examples++ < 5)
                std::fprintf(stderr, "  crossed book: %s bid %u > ask %u (message %llu)\n",
                             dir.of(loc).c_str(), bid, ask, (unsigned long long)n);
        }
        if (n % 1000000 == 0) full_compare();
    }

    void full_compare() {
        ref->for_each_locate([&](uint16_t loc) {
            const OrderBook* b = fast.get_book(loc);
            for (char side : {'B', 'S'}) {
                auto want = ref->levels(loc, side);
                static const std::vector<PriceLevel> none;
                const auto& got = b ? b->levels(side) : none;
                bool same = got.size() == want.size();
                for (size_t k = 0; same && k < got.size(); k++)
                    same = got[k].price == want[k].price && got[k].total_shares == want[k].total_shares &&
                           got[k].order_count == want[k].order_count;
                if (!same) {
                    if (examples++ < 5)
                        std::fprintf(stderr, "  level mismatch: %s %s side\n", dir.of(loc).c_str(),
                                     side == 'B' ? "bid" : "ask");
                    level_mismatch++;
                }
            }
        });
    }
};

__attribute__((format(printf, 2, 3))) void appendf(std::string& out, const char* fmt, ...) {
    char b[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    out += b;
}

std::vector<size_t> parse_list(const char* s) {
    std::vector<size_t> v;
    for (const char* p = s; *p;) {
        v.push_back(std::strtoull(p, const_cast<char**>(&p), 10));
        if (*p == ',') p++;
        else if (*p) break;
    }
    return v;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s FILE [--verify] [--pipeline] [--shards 2,4,8] [--train-fraction F]\n", argv[0]);
        return 2;
    }
    const char* path = argv[1];
    bool verify = false;
    bool pipeline = false;
    std::string md_path, label;
    std::vector<size_t> shard_counts = {2, 4, 8};
    double train_frac = 0.25;
    for (int i = 2; i < argc; i++) {
        if (!std::strcmp(argv[i], "--verify")) verify = true;
        else if (!std::strcmp(argv[i], "--pipeline")) pipeline = true;
        else if (!std::strcmp(argv[i], "--markdown") && i + 1 < argc) md_path = argv[++i];
        else if (!std::strcmp(argv[i], "--label") && i + 1 < argc) label = argv[++i];
        else if (!std::strcmp(argv[i], "--shards") && i + 1 < argc) shard_counts = parse_list(argv[++i]);
        else if (!std::strcmp(argv[i], "--train-fraction") && i + 1 < argc) train_frac = std::strtod(argv[++i], nullptr);
        else { std::fprintf(stderr, "unknown option %s\n", argv[i]); return 2; }
    }

    try {
        MappedFile file(path);
        std::printf("%s: %.2f GB\n\n", path, file.size() / 1e9);

        // 1. Parse only
        ParseOnly po;
        itch::Counts counts;
        auto t0 = Clock::now();
        itch::parse(file.data(), file.size(), po, &counts);
        double t_parse = secs(t0);
        std::printf("Parse only: %llu messages (%llu book-affecting) in %.2fs — %.1f M msgs/s, %.2f GB/s\n",
                    (unsigned long long)counts.messages, (unsigned long long)po.book_msgs, t_parse,
                    counts.messages / t_parse / 1e6, file.size() / t_parse / 1e9);
        std::printf("  by type:");
        for (int t = 0; t < 256; t++)
            if (counts.by_type[t]) std::printf(" %c=%llu", t, (unsigned long long)counts.by_type[t]);
        std::printf("\n\n");

        // 2. Parse + books (+ verification)
        auto fast = std::make_unique<ShardedBookManager>(size_t(1) << 23);
        std::unique_ptr<ReferenceMarket> ref;
        if (verify) ref = std::make_unique<ReferenceMarket>();
        Replay rp(*fast, ref.get(), po.dir);
        t0 = Clock::now();
        itch::parse(file.data(), file.size(), rp);
        double t_book = secs(t0);
        std::printf("Parse + books%s: %.2fs — %.1f M book msgs/s; %zu symbols, %zu live orders at end\n",
                    verify ? " + reference + checks" : "", t_book, rp.n / t_book / 1e6,
                    fast->symbol_count(), fast->live_order_count());
        const auto& st = fast->stats();
        std::printf("  adds %llu, executes %llu, cancels %llu, deletes %llu, replaces %llu\n",
                    (unsigned long long)st.adds, (unsigned long long)st.executes,
                    (unsigned long long)st.cancels, (unsigned long long)st.deletes,
                    (unsigned long long)st.replaces);

        std::string md;  // markdown report, filled as we go
        {
            std::string base = std::string(path).substr(std::string(path).find_last_of('/') + 1);
            appendf(md, "**File:** `%s` (%.2f GB)%s%s  \n", base.c_str(), file.size() / 1e9,
                label.empty() ? "" : " — ", label.c_str());
            appendf(md, "**Messages:** %llu total, %llu book-affecting, %zu symbols with book activity  \n",
                (unsigned long long)counts.messages, (unsigned long long)po.book_msgs,
                fast->symbol_count());
            appendf(md, "**Parse only:** %.1f M msgs/s (%.2f GB/s); **parse + books, 1 thread:** %.1f M book msgs/s%s  \n",
                counts.messages / t_parse / 1e6, file.size() / t_parse / 1e9, rp.n / t_book / 1e6,
                verify ? " (with reference + checks running)" : "");
        }

        bool ok = true;
        if (verify) {
            rp.full_compare();
            bool live_ok = fast->live_order_count() == ref->live_order_count();
            std::printf("\nVerification against the reference book:\n");
            std::printf("  BBO mismatches            %llu\n", (unsigned long long)rp.bbo_mismatch);
            std::printf("  level mismatches          %llu\n", (unsigned long long)rp.level_mismatch);
            std::printf("  live-order count          %s (%zu vs %zu)\n", live_ok ? "match" : "DIFFER",
                        fast->live_order_count(), ref->live_order_count());
            std::printf("  refs to unknown orders    %llu\n", (unsigned long long)st.unknown_ref);
            std::printf("  over-fills                %llu\n", (unsigned long long)st.overfill);
            std::printf("  locate mismatches         %llu\n", (unsigned long long)st.locate_mismatch);
            std::printf("  crossed during mkt hours  %llu  (locked: %llu, reported only)\n",
                        (unsigned long long)rp.crossed, (unsigned long long)rp.locked);
            ok = rp.bbo_mismatch == 0 && rp.level_mismatch == 0 && live_ok && st.unknown_ref == 0 &&
                 st.overfill == 0 && st.locate_mismatch == 0 && rp.crossed == 0;
            std::printf("  => %s\n", ok ? "PASS" : "FAIL");
            appendf(md, "**Verification vs. reference:** %s — %llu BBO / %llu level mismatches, %llu unknown refs, "
                "%llu over-fills, %llu crossed books in market hours (%llu locked)  \n",
                ok ? "PASS" : "FAIL", (unsigned long long)rp.bbo_mismatch,
                (unsigned long long)rp.level_mismatch, (unsigned long long)st.unknown_ref,
                (unsigned long long)st.overfill, (unsigned long long)rp.crossed, (unsigned long long)rp.locked);
        } else {
            appendf(md, "**Verification vs. reference:** not run  \n");
        }

        // 4. Load balance
        std::vector<std::pair<uint64_t, uint16_t>> top;
        for (size_t l = 0; l < po.load.size(); l++)
            if (po.load[l]) top.push_back({po.load[l], static_cast<uint16_t>(l)});
        std::sort(top.rbegin(), top.rend());
        std::printf("\nBusiest symbols (share of %llu book messages):\n", (unsigned long long)po.book_msgs);
        double cum = 0;
        md += "**Busiest symbols (share of book messages):** ";
        for (size_t i = 0; i < std::min<size_t>(10, top.size()); i++) {
            double sh = 100.0 * top[i].first / po.book_msgs;
            cum += sh;
            if (i < 5) appendf(md, "%s%s %.1f%%", i ? ", " : "", po.dir.of(top[i].second).c_str(), sh);
            if (i == 4) appendf(md, " (top 5: %.1f%%)\n\n", cum);
            std::printf("  %2zu. %-8s %6.2f%%  (cumulative %6.2f%%)\n", i + 1,
                        po.dir.of(top[i].second).c_str(), sh, cum);
        }

        SplitLoad split(static_cast<uint64_t>(train_frac * po.book_msgs));
        itch::parse(file.data(), file.size(), split);
        std::printf("\nShard balance (imbalance = busiest shard / average; best speedup = N / imbalance)\n");
        std::printf("  greedy fit on the first %.0f%% of book messages, scored on the remaining %.0f%%\n",
                    100 * train_frac, 100 * (1 - train_frac));
        std::printf("  %6s | %16s | %22s | %22s\n", "shards", "hash", "greedy (fit early)", "greedy (whole-day fit)");
        struct Row { size_t n; double hash_up, greedy_up, hash_meas = 0, greedy_meas = 0; };
        std::vector<Row> rows;
        for (size_t n : shard_counts) {
            if (n == 0) continue;
            double h = ShardMap::hashed(n).imbalance(split.test);
            double g = ShardMap::greedy(split.train, n).imbalance(split.test);
            double o = ShardMap::greedy(po.load, n).imbalance(po.load);
            if (n >= 2) rows.push_back({n, n / h, n / g});
            std::printf("  %6zu | %5.2fx (%5.2fx up) | %9.2fx (%5.2fx up) | %9.2fx (%5.2fx up)\n", n, h, n / h,
                        g, n / g, o, n / o);
        }

        if (pipeline) {
            auto median_mps = [&](size_t threads, const ShardMap* map) {
                std::vector<double> v;
                for (int r = 0; r < 6; r++) {  // first run is a discarded warm-up
                    Pipeline::Config cfg;
                    cfg.num_book_threads = threads;
                    cfg.shard_map = map;
                    auto res = Pipeline(cfg).run_itch(file.data(), file.size());
                    if (r) v.push_back(res.total_messages / (res.total_time_ms / 1000.0) / 1e6);
                }
                std::sort(v.begin(), v.end());
                return v[v.size() / 2];
            };
            std::printf("\nEnd-to-end pipeline on this file (parse in producer -> journal -> N book threads),\n"
                        "median of 5 runs, M book msgs/s (speedup vs 1 thread)\n");
            double base = median_mps(1, nullptr);
            std::printf("  %6s | %18s | %18s\n", "shards", "hash", "greedy (fit early)");
            std::printf("  %6d | %8.1f (%5.2fx) | %18s\n", 1, base, 1.0, "—");
            for (auto& r : rows) {
                ShardMap g = ShardMap::greedy(split.train, r.n);
                double h = median_mps(r.n, nullptr), gg = median_mps(r.n, &g);
                r.hash_meas = h / base;
                r.greedy_meas = gg / base;
                std::printf("  %6zu | %8.1f (%5.2fx) | %8.1f (%5.2fx)\n", r.n, h, h / base, gg, gg / base);
            }
        }

        if (!md_path.empty()) {
            md += pipeline ? "| Shards | Hash: best possible speedup | Greedy: best possible | Hash: measured pipeline | Greedy: measured pipeline |\n| ---: | ---: | ---: | ---: | ---: |\n"
                           : "| Shards | Hash: best possible speedup | Greedy: best possible |\n| ---: | ---: | ---: |\n";
            for (auto& r : rows) {
                if (pipeline) appendf(md, "| %zu | %.2fx | %.2fx | %.2fx | %.2fx |\n", r.n, r.hash_up, r.greedy_up, r.hash_meas, r.greedy_meas);
                else appendf(md, "| %zu | %.2fx | %.2fx |\n", r.n, r.hash_up, r.greedy_up);
            }
            appendf(md, "\n*Best possible speedup = 1 / (busiest shard's share of book messages): the busiest thread sets the pace. "
                "Greedy is fit on the first %.0f%% of the day and scored on the rest.%s*\n", 100 * train_frac,
                pipeline ? " Measured = end-to-end pipeline on this file (parse in producer, N book threads), "
                           "median of 5 runs, vs. 1 thread." : "");
            FILE* out = std::fopen(md_path.c_str(), "w");
            if (!out) throw std::runtime_error("cannot write " + md_path);
            std::fprintf(out, "# ITCH Replay Report\n\n> Generated by `itch_replay --markdown`. Do not edit by hand.\n\n"
                              "<!-- BENCH:itch:BEGIN -->\n%s<!-- BENCH:itch:END -->\n", md.c_str());
            std::fclose(out);
            std::printf("\n[report written to %s]\n", md_path.c_str());
        }
        return ok ? 0 : 1;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
}
