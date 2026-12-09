// Write a synthetic, spec-conformant TotalView-ITCH 5.0 day file.
//
// Layout mirrors a real day: System Event 'O' (start of messages), 'S'
// (start of system hours), a Stock Directory 'R' per symbol, 'Q' (start of
// market hours), the order flow with occasional non-book messages (trades,
// NOII, trading actions), then 'M', 'E', 'C'. The order flow is valid and
// never crossed, so `itch_replay --verify` must report zero anomalies.
//
// usage: make_itch OUT [--messages N] [--symbols S] [--zipf X] [--seed K] [--corrupt]
//   --corrupt  also inject a Delete for an order that never existed and a
//              crossed book during market hours (verification must fail)

#include "itch_codec.h"
#include "order_flow_generator.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s OUT [--messages N] [--symbols S] [--zipf X] [--seed K] [--corrupt]\n", argv[0]);
        return 2;
    }
    const char* out = argv[1];
    size_t n = 2000000;
    bool corrupt = false;
    OrderFlowGenerator::Config cfg;
    cfg.num_symbols = 500;
    cfg.zipf_s = 1.1;
    for (int i = 2; i < argc; i++) {
        auto next = [&]() -> const char* {
            if (i + 1 >= argc) { std::fprintf(stderr, "missing value for %s\n", argv[i]); std::exit(2); }
            return argv[++i];
        };
        if (!std::strcmp(argv[i], "--messages")) n = std::strtoull(next(), nullptr, 10);
        else if (!std::strcmp(argv[i], "--symbols")) cfg.num_symbols = std::strtoull(next(), nullptr, 10);
        else if (!std::strcmp(argv[i], "--zipf")) cfg.zipf_s = std::strtod(next(), nullptr);
        else if (!std::strcmp(argv[i], "--seed")) cfg.seed = std::strtoull(next(), nullptr, 10);
        else if (!std::strcmp(argv[i], "--corrupt")) corrupt = true;
        else { std::fprintf(stderr, "unknown option %s\n", argv[i]); return 2; }
    }

    FILE* f = std::fopen(out, "wb");
    if (!f) { std::perror(out); return 1; }

    const uint64_t SEC = 1000000000ULL;
    const uint64_t open_ts = 34200 * SEC, close_ts = 57600 * SEC;  // 09:30, 16:00
    itch::Writer w;
    auto flush = [&] {
        if (std::fwrite(w.buf.data(), 1, w.buf.size(), f) != w.buf.size()) { std::perror("write"); std::exit(1); }
        w.buf.clear();
    };

    w.system_event('O', 3 * 3600 * SEC);
    w.system_event('S', 4 * 3600 * SEC);
    for (size_t s = 0; s < cfg.num_symbols; s++)
        w.stock_directory(OrderFlowGenerator::locate_of(s), OrderFlowGenerator::ticker_name(s).c_str(),
                          4 * 3600 * SEC + s);
    w.system_event('Q', open_ts);

    OrderFlowGenerator gen(cfg);
    const uint64_t step = n ? (close_ts - open_ts) / (n + 1) : 1;
    size_t other = 0;
    for (size_t i = 0; i < n; i++) {
        DecodedOrder m = gen.next();
        uint64_t ts = open_ts + (i + 1) * step;
        w.order(m, ts, static_cast<unsigned>(i));
        // ~1% non-book traffic, so the parser's skip paths run on real-sized files.
        if (i % 97 == 0) {
            static const char kinds[] = {'P', 'I', 'H', 'Y', 'L', 'N', 'Q', 'B'};
            w.raw(kinds[other++ % sizeof(kinds)], m.stock_locate, ts);
        }
        if (w.buf.size() > (1 << 20)) flush();
    }
    if (corrupt) {
        // Symbol 0's prices are mid +/- ticks; a bid far above any ask crosses it.
        const uint64_t bad = 1ULL << 62;
        w.del(OrderFlowGenerator::locate_of(0), close_ts - 2, bad + 1);  // never added
        w.add(OrderFlowGenerator::locate_of(0), close_ts - 1, bad + 2, 'B', 100,
              OrderFlowGenerator::make_ticker_key(0), 0x7fffffff);       // crosses the book
    }
    w.system_event('M', close_ts);
    w.system_event('E', 20 * 3600 * SEC);
    w.system_event('C', 20 * 3600 * SEC + 1);
    flush();
    std::fclose(f);
    std::printf("wrote %s: %zu order messages, %zu symbols, zipf %.2f, seed %llu%s\n", out, n,
                cfg.num_symbols, cfg.zipf_s, (unsigned long long)cfg.seed, corrupt ? ", CORRUPTED" : "");
    return 0;
}
