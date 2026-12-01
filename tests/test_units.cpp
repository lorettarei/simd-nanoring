// Single-threaded unit tests: FlatOrderMap, OrderBook edge cases, decoder.

#include "order_book.h"
#include "simd_decoder.h"
#include "test_util.h"

#include <chrono>
#include <random>
#include <unordered_map>
#include <vector>

// ------------------------------------------------------------------
// FlatOrderMap
// ------------------------------------------------------------------

static LiveOrder lo(uint64_t ref, uint32_t shares) { return {ref, 100, shares, 'B', true}; }

// Keys whose home slot is identical in a map of `capacity` slots.
static std::vector<uint64_t> colliding_keys(size_t capacity, size_t count) {
    std::vector<uint64_t> out;
    size_t target = FlatOrderMap::hash(1) & (capacity - 1);
    for (uint64_t k = 1; out.size() < count; k++)
        if ((FlatOrderMap::hash(k) & (capacity - 1)) == target) out.push_back(k);
    return out;
}

TEST(flat_map_basic) {
    FlatOrderMap m;
    CHECK(m.find(7) == nullptr);
    m.insert(7, lo(7, 10));
    CHECK(m.find(7) != nullptr);
    CHECK_EQ(m.find(7)->remaining_shares, 10u);
    m.insert(7, lo(7, 20));  // update in place
    CHECK_EQ(m.size(), 1u);
    CHECK_EQ(m.find(7)->remaining_shares, 20u);
    m.erase(7);
    CHECK(m.find(7) == nullptr);
    CHECK_EQ(m.size(), 0u);
    m.erase(7);  // erasing a missing key is a no-op
    CHECK_EQ(m.size(), 0u);
}

TEST(flat_map_collision_chain) {
    FlatOrderMap m;  // 16 slots
    auto keys = colliding_keys(m.capacity(), 5);
    for (auto k : keys) m.insert(k, lo(k, static_cast<uint32_t>(k)));
    for (auto k : keys) {
        CHECK(m.find(k) != nullptr);
        CHECK_EQ(m.find(k)->remaining_shares, static_cast<uint32_t>(k));
    }
    // Removing from the middle of a chain must not hide later entries.
    m.erase(keys[1]);
    CHECK(m.find(keys[1]) == nullptr);
    for (size_t i = 0; i < keys.size(); i++)
        if (i != 1) CHECK(m.find(keys[i]) != nullptr);
}

TEST(flat_map_update_after_tombstone_does_not_duplicate) {
    FlatOrderMap m;
    auto k = colliding_keys(m.capacity(), 2);  // same home slot
    m.insert(k[0], lo(k[0], 1));
    m.insert(k[1], lo(k[1], 2));  // lands one slot after k[0]
    m.erase(k[0]);                // k[0]'s slot becomes a tombstone
    m.insert(k[1], lo(k[1], 3));  // update existing key
    CHECK_EQ(m.size(), 1u);
    CHECK_EQ(m.find(k[1])->remaining_shares, 3u);
    m.erase(k[1]);
    CHECK(m.find(k[1]) == nullptr);  // a stale duplicate would still be found
    CHECK_EQ(m.size(), 0u);
}

TEST(flat_map_grows_from_initial_capacity) {
    FlatOrderMap m;
    const uint64_t N = 200000;
    for (uint64_t k = 1; k <= N; k++) m.insert(k, lo(k, static_cast<uint32_t>(k)));
    CHECK_EQ(m.size(), static_cast<size_t>(N));
    CHECK(m.capacity() >= N);
    for (uint64_t k = 1; k <= N; k++) {
        LiveOrder* p = m.find(k);
        CHECK(p != nullptr);
        CHECK_EQ(p->remaining_shares, static_cast<uint32_t>(k));
    }
    CHECK(m.find(N + 1) == nullptr);
}

TEST(flat_map_key_zero_and_max) {
    // 0 and ~0 double as EMPTY / TOMBSTONE markers internally.
    FlatOrderMap m;
    m.insert(0, lo(0, 5));
    m.insert(~uint64_t(0), lo(~uint64_t(0), 6));
    CHECK(m.find(0) != nullptr);
    CHECK(m.find(~uint64_t(0)) != nullptr);
    m.erase(0);
    CHECK(m.find(0) == nullptr);
    CHECK(m.find(~uint64_t(0)) != nullptr);
}

TEST(flat_map_random_ops_match_unordered_map) {
    std::mt19937_64 rng(7);
    FlatOrderMap m;
    std::unordered_map<uint64_t, uint32_t> ref;
    for (int i = 0; i < 300000; i++) {
        uint64_t k = rng() % 2000;  // small key space: heavy reuse + tombstones
        int op = static_cast<int>(rng() % 3);
        if (op == 0) {
            uint32_t v = static_cast<uint32_t>(rng());
            m.insert(k, lo(k, v));
            ref[k] = v;
        } else if (op == 1) {
            m.erase(k);
            ref.erase(k);
        } else {
            LiveOrder* p = m.find(k);
            auto it = ref.find(k);
            CHECK_EQ(p != nullptr, it != ref.end());
            if (p) CHECK_EQ(p->remaining_shares, it->second);
        }
        CHECK_EQ(m.size(), ref.size());
    }
}

TEST(flat_map_tombstones_do_not_degrade_lookups) {
    // Insert/erase churn with a tiny live set. If tombstones are never
    // reclaimed, every EMPTY slot eventually disappears and each miss scans
    // the whole table.
    FlatOrderMap m;
    m.reserve(1 << 16);
    for (uint64_t k = 1; k <= (1u << 21); k++) {
        m.insert(k, lo(k, 1));
        m.erase(k);
    }
    auto t0 = std::chrono::steady_clock::now();
    size_t found = 0;
    for (uint64_t k = 1u << 20; k < (1u << 20) + 100000; k++) found += m.find(k) != nullptr;
    double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    CHECK_EQ(found, 0u);
    if (s > 0.5) FAIL_MSG("100k misses took " << s << "s: tombstones are not being reclaimed");
}

// ------------------------------------------------------------------
// OrderBook edge cases (the fuzzer covers these statistically; these pin
// down specific behaviors with readable expectations)
// ------------------------------------------------------------------

static DecodedOrder add(uint64_t ref, char side, uint32_t price, uint32_t shares) {
    DecodedOrder m{};
    m.type = DecodedOrder::Type::Add;
    m.order_ref = ref;
    m.side = side;
    m.price = price;
    m.shares = shares;
    return m;
}
static DecodedOrder exec(uint64_t ref, uint32_t shares) {
    DecodedOrder m{};
    m.type = DecodedOrder::Type::Execute;
    m.order_ref = ref;
    m.shares = shares;
    return m;
}
static DecodedOrder del(uint64_t ref) {
    DecodedOrder m{};
    m.type = DecodedOrder::Type::Delete;
    m.order_ref = ref;
    return m;
}
static DecodedOrder repl(uint64_t ref, uint64_t new_ref, uint32_t price, uint32_t shares) {
    DecodedOrder m{};
    m.type = DecodedOrder::Type::Replace;
    m.order_ref = ref;
    m.new_order_ref = new_ref;
    m.price = price;
    m.shares = shares;
    return m;
}

TEST(book_partial_execute_keeps_order_count) {
    OrderBook b;
    b.apply(add(1, 'B', 100, 10));
    b.apply(add(2, 'B', 100, 10));
    b.apply(exec(1, 4));  // partial: both orders still rest at 100
    auto lv = b.levels('B');
    CHECK_EQ(lv.size(), 1u);
    CHECK_EQ(lv[0].total_shares, 16u);
    CHECK_EQ(lv[0].order_count, 2u);
    b.apply(exec(1, 6));  // full fill of order 1
    lv = b.levels('B');
    CHECK_EQ(lv[0].total_shares, 10u);
    CHECK_EQ(lv[0].order_count, 1u);
}

TEST(book_full_execute_removes_level_and_updates_bbo) {
    OrderBook b;
    b.apply(add(1, 'S', 105, 5));
    b.apply(add(2, 'S', 106, 5));
    CHECK_EQ(b.best_ask(), 105u);
    b.apply(exec(1, 5));
    CHECK_EQ(b.best_ask(), 106u);
    CHECK_EQ(b.levels('S').size(), 1u);
}

TEST(book_replace_moves_price_and_keeps_side) {
    OrderBook b;
    b.apply(add(1, 'B', 100, 10));
    b.apply(add(2, 'B', 99, 10));
    b.apply(repl(1, 3, 98, 7));
    CHECK_EQ(b.best_bid(), 99u);
    auto lv = b.levels('B');
    CHECK_EQ(lv.size(), 2u);
    CHECK_EQ(lv[1].price, 98u);
    CHECK_EQ(lv[1].total_shares, 7u);
    b.apply(del(1));  // old ref is gone
    CHECK_EQ(b.levels('B').size(), 2u);
    b.apply(del(3));
    CHECK_EQ(b.levels('B').size(), 1u);
}

TEST(book_deeper_than_fixed_level_array) {
    // More distinct prices than OrderBook::RESERVED_LEVELS on one side.
    OrderBook b;
    const uint32_t n = 1000;
    for (uint32_t i = 0; i < n; i++) b.apply(add(i + 1, 'B', 10000 + i, 1));
    CHECK_EQ(b.levels('B').size(), static_cast<size_t>(n));
    CHECK_EQ(b.best_bid(), 10000u + n - 1);
    // Peel from the top: the next level must always become the best bid.
    for (uint32_t i = n; i > 1; i--) {
        b.apply(del(i));
        CHECK_EQ(b.best_bid(), 10000u + i - 2);
    }
}

TEST(book_unknown_refs_are_ignored) {
    OrderBook b;
    b.apply(add(1, 'B', 100, 10));
    b.apply(exec(42, 5));
    b.apply(del(43));
    b.apply(repl(44, 45, 101, 1));
    CHECK_EQ(b.best_bid(), 100u);
    CHECK_EQ(b.levels('B')[0].total_shares, 10u);
    CHECK_EQ(b.live_order_count(), 1u);
}

// ------------------------------------------------------------------
// Decoder: encode exactly per the ITCH 5.0 spec (big-endian), decode, compare
// ------------------------------------------------------------------

namespace {
struct Enc {
    std::vector<uint8_t> buf;
    void u8(uint8_t v) { buf.push_back(v); }
    void be(uint64_t v, int bytes) {
        for (int i = bytes - 1; i >= 0; i--) buf.push_back(static_cast<uint8_t>(v >> (8 * i)));
    }
    void raw(const char* s, size_t n) { buf.insert(buf.end(), s, s + n); }
    // Writes the 2-byte length prefix, then the message produced by body().
    template <typename F>
    void msg(F&& body) {
        size_t at = buf.size();
        be(0, 2);
        body();
        size_t len = buf.size() - at - 2;
        buf[at] = static_cast<uint8_t>(len >> 8);
        buf[at + 1] = static_cast<uint8_t>(len);
    }
};
}  // namespace

TEST(decoder_matches_itch_spec) {
    const uint64_t ref = 0x0102030405060708ULL, new_ref = 0x1112131415161718ULL;
    Enc e;
    e.msg([&] {  // A: type, locate, tracking, ts(6), ref, side, shares, stock, price
        e.u8('A'); e.be(7, 2); e.be(0, 2); e.be(123456789, 6);
        e.be(ref, 8); e.u8('S'); e.be(300, 4); e.raw("AAPL    ", 8); e.be(1234500, 4);
    });
    e.msg([&] {  // E: type, locate, tracking, ts, ref, executed shares, match number
        e.u8('E'); e.be(7, 2); e.be(0, 2); e.be(1, 6); e.be(ref, 8); e.be(120, 4); e.be(99, 8);
    });
    e.msg([&] {  // U: type, locate, tracking, ts, orig ref, new ref, shares, price
        e.u8('U'); e.be(7, 2); e.be(0, 2); e.be(2, 6);
        e.be(ref, 8); e.be(new_ref, 8); e.be(50, 4); e.be(1234600, 4);
    });
    e.msg([&] {  // D: type, locate, tracking, ts, ref
        e.u8('D'); e.be(7, 2); e.be(0, 2); e.be(3, 6); e.be(new_ref, 8);
    });

    std::vector<DecodedOrder> out(8);
    size_t n = SimdDecoder::decode_stream(e.buf.data(), e.buf.size(), out.data(), out.size());
    CHECK_EQ(n, 4u);

    CHECK(out[0].type == DecodedOrder::Type::Add);
    CHECK_EQ(out[0].order_ref, ref);
    CHECK_EQ(out[0].side, 'S');
    CHECK_EQ(out[0].shares, 300u);
    CHECK_EQ(out[0].price, 1234500u);
    CHECK_EQ(out[0].ticker_key, ticker_to_key("AAPL    "));

    CHECK(out[1].type == DecodedOrder::Type::Execute);
    CHECK_EQ(out[1].order_ref, ref);
    CHECK_EQ(out[1].shares, 120u);

    CHECK(out[2].type == DecodedOrder::Type::Replace);
    CHECK_EQ(out[2].order_ref, ref);
    CHECK_EQ(out[2].new_order_ref, new_ref);
    CHECK_EQ(out[2].shares, 50u);
    CHECK_EQ(out[2].price, 1234600u);

    CHECK(out[3].type == DecodedOrder::Type::Delete);
    CHECK_EQ(out[3].order_ref, new_ref);
}

TEST(decoder_simd_batch_matches_stream_decode) {
    std::mt19937_64 rng(3);
    const size_t n = 1003;  // not a multiple of 4: exercises the scalar tail
    std::vector<ItchAddOrder> raw(n);
    Enc e;
    for (size_t i = 0; i < n; i++) {
        uint64_t ref = rng();
        uint32_t shares = static_cast<uint32_t>(rng() % 100000);
        uint32_t price = static_cast<uint32_t>(rng() % 100000000);
        char side = (rng() & 1) ? 'B' : 'S';
        char stock[9];
        std::snprintf(stock, sizeof(stock), "T%07zu", i % 50);
        e.msg([&] {
            e.u8('A'); e.be(1, 2); e.be(0, 2); e.be(0, 6);
            e.be(ref, 8); e.u8(static_cast<uint8_t>(side)); e.be(shares, 4); e.raw(stock, 8); e.be(price, 4);
        });
        std::memcpy(&raw[i], e.buf.data() + e.buf.size() - sizeof(ItchAddOrder), sizeof(ItchAddOrder));
    }
    std::vector<DecodedOrder> a(n), b(n);
    CHECK_EQ(SimdDecoder::decode_stream(e.buf.data(), e.buf.size(), a.data(), n), n);
    CHECK_EQ(SimdDecoder::decode_add_orders_simd(raw.data(), n, b.data()), n);
    for (size_t i = 0; i < n; i++) {
        CHECK_EQ(a[i].order_ref, b[i].order_ref);
        CHECK_EQ(a[i].price, b[i].price);
        CHECK_EQ(a[i].shares, b[i].shares);
        CHECK_EQ(a[i].side, b[i].side);
        CHECK_EQ(a[i].ticker_key, b[i].ticker_key);
    }
}

int main(int argc, char** argv) { return run_tests(argc, argv); }
