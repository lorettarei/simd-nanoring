#pragma once
#include "itch_messages.h"
#include "simd_decoder.h"
#include "broadcast_journal.h"
#include "order_book.h"

#include <atomic>
#include <thread>
#include <vector>
#include <chrono>
#include <cstring>
#include <functional>
#include <algorithm>

#if defined(__linux__)
#include <pthread.h>
#include <sched.h>
#endif

// Platform-agnostic spin-wait hint
static inline void cpu_pause() {
#if defined(__x86_64__) || defined(_M_X64)
    _mm_pause();
#elif defined(__aarch64__) || defined(_M_ARM64)
    __asm__ volatile("yield" ::: "memory");
#endif
}

// Platform-agnostic core pinning (Linux only; no-op on macOS)
static inline void pin_to_core([[maybe_unused]] int core_id) {
#if defined(__linux__)
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    CPU_SET(core_id, &cpuset);
    pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cpuset);
#endif
}

// Latency measurement: stores per-message publish timestamps so consumers
// can compute true end-to-end (producer-publish → consumer-read) latency.
struct LatencyTracker {
    static constexpr size_t MAX_SAMPLES = 1000000;

    std::vector<uint64_t> samples;
    size_t count = 0;

    LatencyTracker() { samples.resize(MAX_SAMPLES); }

    void record(uint64_t ns) {
        if (count < MAX_SAMPLES) {
            samples[count++] = ns;
        }
    }

    void sort_samples() {
        std::sort(samples.begin(), samples.begin() + count);
    }

    uint64_t percentile(double p) const {
        if (count == 0) return 0;
        size_t idx = static_cast<size_t>(p * count);
        if (idx >= count) idx = count - 1;
        return samples[idx];
    }
};

// Which shard owns a symbol. Every component that partitions by symbol must
// use this one function so that routing and ownership always agree.
// Full 64-bit avalanche (murmur3 fmix64): ticker keys often differ only in a
// few high bytes ("GOOG    " vs "GOOGL   "), so a weak mix would pile many
// symbols onto one shard.
inline size_t shard_for(uint64_t ticker_key, size_t num_shards) {
    uint64_t h = ticker_key;
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53ULL;
    h ^= h >> 33;
    return static_cast<size_t>(h % num_shards);
}

// Distinct ticker keys in an order stream — the "symbol universe". Real ITCH
// feeds announce this via Stock Directory ('R') messages before the open.
inline std::vector<uint64_t> unique_tickers(const DecodedOrder* orders, size_t n) {
    std::vector<uint64_t> keys;
    for (size_t i = 0; i < n; i++) {
        uint64_t k = orders[i].ticker_key;
        if (std::find(keys.begin(), keys.end(), k) == keys.end()) keys.push_back(k);
    }
    return keys;
}

// The broadcast journal carrying decoded orders between pipeline stages
using OrderJournal = BroadcastJournal<131072>;  // 128K slot ring

// Full pipeline: Decoder → Journal → N Sharded Book Threads
class Pipeline {
public:
    struct Config {
        size_t num_book_threads = 4;
        size_t num_symbols = 64;       // total symbols in universe
        size_t decode_batch_size = 256; // messages decoded before publishing
        bool measure_latency = true;
        // If set, books for these symbols are created (and their order maps
        // allocated) before the clock starts.
        const std::vector<uint64_t>* symbols = nullptr;
        bool keep_books = false;  // move final books into Results (tests)
    };

    struct Results {
        double total_time_ms = 0;
        double decode_time_ms = 0;
        size_t total_messages = 0;
        size_t messages_per_thread = 0;
        double throughput_mpps = 0;
        LatencyTracker latency;

        // Per-thread stats
        std::vector<size_t> thread_message_counts;
        std::vector<double> thread_throughputs;
        std::vector<ShardedBookManager> books;  // filled only if keep_books
    };

    Pipeline(const Config& cfg) : config_(cfg) {}

    // Run the full pipeline on pre-decoded orders (for controlled benchmarking)
    Results run(const DecodedOrder* orders, size_t num_orders) {
        Results results;
        results.total_messages = num_orders;
        results.thread_message_counts.resize(config_.num_book_threads, 0);
        results.thread_throughputs.resize(config_.num_book_threads, 0);

        OrderJournal journal;
        journal.set_consumer_count(config_.num_book_threads);
        std::atomic<bool> producer_done{false};
        std::vector<ShardedBookManager> shard_managers(config_.num_book_threads);
        std::vector<std::thread> consumers;

        // Per-message publish timestamps for true end-to-end latency
        std::vector<uint64_t> publish_ts;
        if (config_.measure_latency) {
            publish_ts.resize(num_orders, 0);
        }

        // Assign symbol shards: symbol hash % num_threads
        auto get_shard = [this](uint64_t ticker_key) -> size_t {
            return shard_for(ticker_key, config_.num_book_threads);
        };

        if (config_.symbols)
            for (uint64_t k : *config_.symbols) shard_managers[get_shard(k)].register_symbol(k);

        // --- STAGE 2: Book Builder Threads ---
        auto start_time = std::chrono::high_resolution_clock::now();

        // Consumer threads with local-cached sequence (reduces atomic loads)
        for (size_t t = 0; t < config_.num_book_threads; t++) {
            consumers.emplace_back([&, t]() {
                pin_to_core(static_cast<int>(t + 1));

                size_t local_seq = 0;
                size_t cached_published = 0;
                size_t local_count = 0;

                while (true) {
                    if (local_seq >= cached_published) {
                        cached_published = journal.get_published_index();
                        if (local_seq >= cached_published) {
                            if (producer_done.load(std::memory_order_acquire) &&
                                local_seq >= journal.get_published_index()) {
                                break;
                            }
                            cpu_pause();
                            continue;
                        }
                    }

                    while (local_seq < cached_published) {
                        const DecodedOrder& order = journal.get_payload<DecodedOrder>(local_seq);

                        if (get_shard(order.ticker_key) == t) {
                            shard_managers[t].apply(order);
                            local_count++;

                            if (config_.measure_latency && t == 0 && (local_seq % 1000 == 0)) {
                                auto now = std::chrono::high_resolution_clock::now();
                                uint64_t consume_ns = static_cast<uint64_t>(
                                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                                        now - start_time).count());
                                uint64_t pub_ns = publish_ts[local_seq];
                                if (consume_ns > pub_ns) {
                                    results.latency.record(consume_ns - pub_ns);
                                }
                            }
                        }
                        local_seq++;
                    }

                    journal.report_consumer_progress(t, local_seq);
                }

                results.thread_message_counts[t] = local_count;
            });
        }

        // --- STAGE 1: Producer (Decoder → Journal, batched publish) ---
        static constexpr size_t PUBLISH_BATCH = 64;
        auto decode_start = std::chrono::high_resolution_clock::now();

        for (size_t i = 0; i < num_orders; i++) {
            // Lossless gating: spin until writing slot i cannot lap the
            // slowest consumer. Without this, runs longer than the ring
            // capacity would silently overwrite unread slots.
            while (!journal.can_publish(i)) {
                cpu_pause();
            }
            if (config_.measure_latency) {
                auto now = std::chrono::high_resolution_clock::now();
                publish_ts[i] = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        now - start_time).count());
            }
            journal.publish_payload(i, orders[i]);
            if ((i + 1) % PUBLISH_BATCH == 0 || i == num_orders - 1) {
                journal.publish_fence(i + 1);
            }
        }

        auto decode_end = std::chrono::high_resolution_clock::now();
        results.decode_time_ms = std::chrono::duration<double, std::milli>(
            decode_end - decode_start).count();

        producer_done.store(true, std::memory_order_release);

        // --- Join ---
        for (auto& t : consumers) { t.join(); }

        auto end_time = std::chrono::high_resolution_clock::now();
        results.total_time_ms = std::chrono::duration<double, std::milli>(
            end_time - start_time).count();
        results.throughput_mpps = (num_orders / 1e6) / (results.total_time_ms / 1000.0);

        for (size_t t = 0; t < config_.num_book_threads; t++) {
            results.thread_throughputs[t] = (results.thread_message_counts[t] / 1e6) /
                                            (results.total_time_ms / 1000.0);
        }

        if (config_.keep_books) results.books = std::move(shard_managers);
        return results;
    }

private:
    Config config_;
};
