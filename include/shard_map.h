#pragma once
// Symbol -> shard assignment, keyed by ITCH stock_locate.
//
// Every ITCH message carries stock_locate, so routing never needs an order
// lookup. Two assignments:
//   - hash:   shard_for(locate) — stateless, ignores load
//   - greedy: longest-processing-time first — symbols sorted by observed
//             message count (e.g. from an earlier part of the day), each
//             given to the currently least-loaded shard

#include "itch_messages.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <numeric>
#include <vector>

// Full 64-bit avalanche (murmur3 fmix64). Keys that differ only in a few
// bits must still spread across shards.
inline size_t shard_for(uint64_t key, size_t num_shards) {
    uint64_t h = key;
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53ULL;
    h ^= h >> 33;
    return static_cast<size_t>(h % num_shards);
}

class ShardMap {
public:
    static constexpr size_t NUM_LOCATES = 1 << 16;

    static ShardMap hashed(size_t num_shards) {
        ShardMap m(num_shards);
        for (size_t loc = 0; loc < NUM_LOCATES; loc++)
            m.shard_[loc] = static_cast<uint16_t>(shard_for(loc, num_shards));
        return m;
    }

    // `load[locate]` = expected work per symbol (e.g. message counts).
    // Symbols with zero load fall back to the hash assignment.
    static ShardMap greedy(const std::vector<uint64_t>& load, size_t num_shards) {
        ShardMap m = hashed(num_shards);
        std::vector<uint32_t> order;
        for (size_t loc = 0; loc < load.size() && loc < NUM_LOCATES; loc++)
            if (load[loc] > 0) order.push_back(static_cast<uint32_t>(loc));
        std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
            return load[a] != load[b] ? load[a] > load[b] : a < b;
        });
        std::vector<uint64_t> total(num_shards, 0);
        for (uint32_t loc : order) {
            size_t best = static_cast<size_t>(
                std::min_element(total.begin(), total.end()) - total.begin());
            m.shard_[loc] = static_cast<uint16_t>(best);
            total[best] += load[loc];
        }
        return m;
    }

    size_t operator()(uint16_t locate) const { return shard_[locate]; }
    size_t num_shards() const { return n_; }

    // Per-shard total of `load` under this assignment.
    std::vector<uint64_t> shard_loads(const std::vector<uint64_t>& load) const {
        std::vector<uint64_t> out(n_, 0);
        for (size_t loc = 0; loc < load.size() && loc < NUM_LOCATES; loc++) out[shard_[loc]] += load[loc];
        return out;
    }

    // max shard load / mean shard load: 1.0 is perfect; with N shards, the
    // best possible parallel speedup is N / imbalance.
    double imbalance(const std::vector<uint64_t>& load) const {
        auto per = shard_loads(load);
        uint64_t sum = std::accumulate(per.begin(), per.end(), uint64_t{0});
        if (sum == 0) return 1.0;
        uint64_t mx = *std::max_element(per.begin(), per.end());
        return static_cast<double>(mx) * static_cast<double>(n_) / static_cast<double>(sum);
    }

private:
    explicit ShardMap(size_t n) : n_(n), shard_(NUM_LOCATES, 0) {}
    size_t n_;
    std::vector<uint16_t> shard_;
};

// Distinct stock_locates in an order stream (the symbol universe; real ITCH
// announces it with Stock Directory messages before the open).
inline std::vector<uint16_t> unique_locates(const DecodedOrder* orders, size_t n) {
    std::vector<bool> seen(ShardMap::NUM_LOCATES, false);
    std::vector<uint16_t> out;
    for (size_t i = 0; i < n; i++) {
        uint16_t l = orders[i].stock_locate;
        if (!seen[l]) {
            seen[l] = true;
            out.push_back(l);
        }
    }
    return out;
}
