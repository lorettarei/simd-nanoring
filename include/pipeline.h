#pragma once
#include "itch_messages.h"
#include "simd_decoder.h"
#include "broadcast_journal.h"
#include "order_book.h"
#include "shard_map.h"
#include "itch_codec.h"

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

// The broadcast journal carrying decoded orders between pipeline stages
using OrderJournal = BroadcastJournal<131072>;  // 128K slot ring

// Full pipeline: Decoder → Journal → N Sharded Book Threads
class Pipeline {
public:
    struct Config {
        size_t num_book_threads = 4;
        bool measure_latency = true;
        // If set, books for these stock_locates are created before the clock starts.
        const std::vector<uint16_t>* locates = nullptr;
        // locate -> shard; nullptr = ShardMap::hashed(num_book_threads).
        const ShardMap* shard_map = nullptr;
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
    // Pre-decoded orders (controlled benchmarking).
    Results run(const DecodedOrder* orders, size_t num_orders) {
        return run_impl(num_orders, [&](auto& publish) {
            for (size_t i = 0; i < num_orders; i++) publish(orders[i]);
        });
    }

    // End to end from a raw ITCH 5.0 byte stream (e.g. a MappedFile): the
    // producer thread parses and publishes; book threads consume. Latency
    // sampling is not supported here (message count unknown up front).
    Results run_itch(const uint8_t* data, size_t len) {
        Config saved = config_;
        config_.measure_latency = false;
        Results r = run_impl(0, [&](auto& publish) {
            struct H {
                decltype(publish)& pub;
                void on_order(const DecodedOrder& o) { pub(o); }
                void on_stock_directory(uint16_t, const char*) {}
                void on_system_event(char, uint64_t) {}
            } h{publish};
            itch::parse(data, len, h);
        });
        config_ = saved;
        return r;
    }

private:
    // produce(publish) must call publish(const DecodedOrder&) once per message.
    template <typename Producer>
    Results run_impl(size_t expected_messages, Producer&& produce) {
        Results results;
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
            publish_ts.resize(expected_messages, 0);
        }

        // Symbol -> shard by stock_locate (present on every ITCH message).
        ShardMap hashed = config_.shard_map ? ShardMap::hashed(1) : ShardMap::hashed(config_.num_book_threads);
        const ShardMap& get_shard = config_.shard_map ? *config_.shard_map : hashed;

        if (config_.locates)
            for (uint16_t l : *config_.locates) shard_managers[get_shard(l)].register_symbol(l);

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

                        if (get_shard(order.stock_locate) == t) {
                            shard_managers[t].apply(order);
                            local_count++;

                            if (config_.measure_latency && t == 0 && (local_seq % 1000 == 0) &&
                                local_seq < publish_ts.size()) {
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

        size_t seq = 0;
        auto publish = [&](const DecodedOrder& o) {
            // Lossless gating: spin until writing slot `seq` cannot lap the
            // slowest consumer. Without this, runs longer than the ring
            // capacity would silently overwrite unread slots.
            while (!journal.can_publish(seq)) cpu_pause();
            if (config_.measure_latency && seq < publish_ts.size()) {
                auto now = std::chrono::high_resolution_clock::now();
                publish_ts[seq] = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(now - start_time).count());
            }
            journal.publish_payload(seq, o);
            seq++;
            if (seq % PUBLISH_BATCH == 0) journal.publish_fence(seq);
        };
        produce(publish);
        journal.publish_fence(seq);  // flush the last partial batch
        size_t num_orders = seq;
        results.total_messages = num_orders;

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
