#include <iostream>
#include <vector>
#include <chrono>
#include <cstring>
#include <random>
#include <iomanip>

#include "itch_messages.h"
#include "simd_decoder.h"
#include "pipeline.h"
#include "order_flow_generator.h"

int main(int argc, char* argv[]) {
    size_t num_messages = 20000000;
    size_t num_threads = 4;

    if (argc > 1) num_threads = std::stoul(argv[1]);
    if (argc > 2) num_messages = std::stoul(argv[2]);

    std::cout << "╔══════════════════════════════════════════════════╗\n";
    std::cout << "║     SIMD NanoRing — Pipeline Market Data Engine  ║\n";
    std::cout << "╚══════════════════════════════════════════════════╝\n\n";

    std::cout << "[Config] Messages: " << num_messages / 1000000 << "M"
              << " | Book Threads: " << num_threads
              << " | Symbols: " << OrderFlowGenerator::Config{}.num_symbols << "\n";
    std::cout << "[Platform] " <<
#if defined(__aarch64__)
        "ARM64 NEON"
#elif defined(__x86_64__)
        "x86-64 AVX2"
#else
        "Scalar"
#endif
        << " | HW Threads: " << std::thread::hardware_concurrency() << "\n\n";

    // --- Stage 0: Generate valid order flow + its wire-format Add Orders ---
    std::cout << "[Stage 0] Generating " << num_messages / 1000000 << "M order messages...\n";
    OrderFlowGenerator flow(OrderFlowGenerator::Config{});
    std::vector<DecodedOrder> orders = flow.generate(num_messages);

    std::vector<ItchAddOrder> raw_messages(num_messages);
    std::vector<DecodedOrder> decoded(num_messages);
    for (size_t i = 0; i < num_messages; i++) {
        raw_messages[i] = {};
        raw_messages[i].message_type = 'A';
        raw_messages[i].order_ref_num = __builtin_bswap64(orders[i].order_ref);  // big-endian on the wire
        raw_messages[i].buy_sell_indicator = orders[i].side;
        raw_messages[i].shares = __builtin_bswap32(orders[i].shares);
        std::memcpy(raw_messages[i].stock, &orders[i].ticker_key, 8);
        raw_messages[i].price = __builtin_bswap32(orders[i].price);
    }

    // --- Stage 1: SIMD Decode (throughput demo on the Add-order encoding) ---
    std::cout << "[Stage 1] SIMD Decoding " << num_messages / 1000000 << "M messages...\n";
    auto decode_start = std::chrono::high_resolution_clock::now();

    size_t num_decoded = SimdDecoder::decode_add_orders_simd(
        raw_messages.data(), num_messages, decoded.data());

    auto decode_end = std::chrono::high_resolution_clock::now();
    double decode_ms = std::chrono::duration<double, std::milli>(decode_end - decode_start).count();
    double decode_mpps = (num_decoded / 1e6) / (decode_ms / 1000.0);

    std::cout << "         Decoded: " << num_decoded << " messages in "
              << std::fixed << std::setprecision(2) << decode_ms << " ms ("
              << decode_mpps << " Mpps)\n\n";

    // --- Stage 2+3: Pipeline (Journal → Sharded Books) ---
    std::cout << "[Stage 2] Broadcasting via zero-copy journal...\n";
    std::cout << "[Stage 3] " << num_threads << " sharded book threads processing...\n\n";

    Pipeline::Config cfg;
    cfg.num_book_threads = num_threads;
    cfg.measure_latency = true;
    auto locates = flow.symbol_locates();
    cfg.locates = &locates;

    Pipeline pipeline(cfg);
    auto results = pipeline.run(orders.data(), orders.size());

    // --- Results ---
    std::cout << "┌──────────────────────────────────────────────────┐\n";
    std::cout << "│              PERFORMANCE RESULTS                  │\n";
    std::cout << "├──────────────────────────────────────────────────┤\n";
    std::cout << "│ Total Pipeline Time : " << std::setw(10) << std::fixed
              << std::setprecision(2) << results.total_time_ms << " ms          │\n";
    std::cout << "│ Throughput          : " << std::setw(10) << std::fixed
              << std::setprecision(2) << results.throughput_mpps << " Mpps        │\n";
    std::cout << "│ Decode Stage        : " << std::setw(10) << std::fixed
              << std::setprecision(2) << decode_ms << " ms          │\n";
    std::cout << "├──────────────────────────────────────────────────┤\n";
    std::cout << "│ Per-Thread Message Distribution:                  │\n";

    for (size_t t = 0; t < results.thread_message_counts.size(); t++) {
        std::cout << "│   Thread " << t << ": " << std::setw(10)
                  << results.thread_message_counts[t] << " msgs ("
                  << std::fixed << std::setprecision(2)
                  << results.thread_throughputs[t] << " Mpps)  │\n";
    }

    std::cout << "└──────────────────────────────────────────────────┘\n";

    // Latency (if measured)
    if (results.latency.count > 0) {
        results.latency.sort_samples();
        std::cout << "\n┌──────────────────────────────────────────────────┐\n";
        std::cout << "│              LATENCY PERCENTILES                  │\n";
        std::cout << "├──────────────────────────────────────────────────┤\n";
        std::cout << "│ P50   : " << std::setw(8) << results.latency.percentile(0.50) << " ns                        │\n";
        std::cout << "│ P90   : " << std::setw(8) << results.latency.percentile(0.90) << " ns                        │\n";
        std::cout << "│ P99   : " << std::setw(8) << results.latency.percentile(0.99) << " ns                        │\n";
        std::cout << "│ P99.9 : " << std::setw(8) << results.latency.percentile(0.999) << " ns                        │\n";
        std::cout << "└──────────────────────────────────────────────────┘\n";
    }

    return 0;
}
