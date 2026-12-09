// ITCH 5.0 parser, encoder, mmap reader, and SIMD batch decoder.
//
// The parser is checked against a hand-rolled byte encoder (Enc) written
// directly from the spec, NOT against itch::Writer — so a misunderstanding
// shared by the project's encoder and parser cannot hide.

#include "itch_codec.h"
#include "mapped_file.h"
#include "order_book.h"
#include "order_flow_generator.h"
#include "simd_decoder.h"
#include "test_util.h"

#include <cstdio>
#include <random>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

struct Enc {
    std::vector<uint8_t> buf;
    void u8(uint8_t v) { buf.push_back(v); }
    void be(uint64_t v, int bytes) {
        for (int i = bytes - 1; i >= 0; i--) buf.push_back(static_cast<uint8_t>(v >> (8 * i)));
    }
    void raw(const char* s, size_t n) { buf.insert(buf.end(), s, s + n); }
    void zeros(size_t n) { buf.resize(buf.size() + n, 0); }
    // 2-byte length prefix, then whatever body() writes.
    template <typename F>
    void msg(F&& body) {
        size_t at = buf.size();
        be(0, 2);
        body();
        size_t len = buf.size() - at - 2;
        buf[at] = static_cast<uint8_t>(len >> 8);
        buf[at + 1] = static_cast<uint8_t>(len);
    }
    // type, locate, tracking, 6-byte timestamp
    void hdr(char type, uint16_t locate, uint64_t ts) {
        u8(static_cast<uint8_t>(type));
        be(locate, 2);
        be(0, 2);
        be(ts, 6);
    }
};

struct Collect {
    std::vector<DecodedOrder> orders;
    std::vector<std::pair<uint16_t, std::string>> directory;
    std::vector<std::pair<char, uint64_t>> events;
    void on_order(const DecodedOrder& o) { orders.push_back(o); }
    void on_stock_directory(uint16_t loc, const char* s) { directory.push_back({loc, std::string(s, 8)}); }
    void on_system_event(char c, uint64_t ts) { events.push_back({c, ts}); }
};

// Spec lengths, typed in independently of itch::message_lengths().
const std::vector<std::pair<char, uint16_t>> kSpec = {
    {'S', 12}, {'R', 39}, {'H', 25}, {'Y', 20}, {'L', 26}, {'V', 35}, {'W', 12}, {'K', 28},
    {'J', 35}, {'h', 21}, {'A', 36}, {'F', 40}, {'E', 31}, {'C', 36}, {'X', 23}, {'D', 19},
    {'U', 35}, {'P', 44}, {'Q', 40}, {'B', 19}, {'I', 50}, {'N', 20}, {'O', 48}};

}  // namespace

TEST(parser_decodes_book_messages_per_spec) {
    const uint64_t ref = 0x0102030405060708ULL, new_ref = 0x1112131415161718ULL;
    Enc e;
    e.msg([&] { e.hdr('S', 0, 3600ULL * 1000000000ULL * 4); e.u8('O'); });
    e.msg([&] {  // R: stock, then 23 bytes of attributes
        e.hdr('R', 7, 1); e.raw("AAPL    ", 8); e.zeros(39 - 11 - 8);
    });
    e.msg([&] {  // A: ref, side, shares, stock, price
        e.hdr('A', 7, 123456789); e.be(ref, 8); e.u8('S'); e.be(300, 4); e.raw("AAPL    ", 8); e.be(1234500, 4);
    });
    e.msg([&] {  // F: same as A + 4-byte MPID
        e.hdr('F', 7, 2); e.be(ref + 1, 8); e.u8('B'); e.be(100, 4); e.raw("AAPL    ", 8); e.be(1234400, 4); e.raw("GSCO", 4);
    });
    e.msg([&] {  // E: ref, executed shares, match number
        e.hdr('E', 7, 3); e.be(ref, 8); e.be(120, 4); e.be(99, 8);
    });
    e.msg([&] {  // C: ref, shares, match, printable, execution price
        e.hdr('C', 7, 4); e.be(ref, 8); e.be(30, 4); e.be(100, 8); e.u8('Y'); e.be(1234300, 4);
    });
    e.msg([&] {  // X: ref, cancelled shares
        e.hdr('X', 7, 5); e.be(ref + 1, 8); e.be(40, 4);
    });
    e.msg([&] {  // U: original ref, new ref, shares, price
        e.hdr('U', 7, 6); e.be(ref, 8); e.be(new_ref, 8); e.be(50, 4); e.be(1234600, 4);
    });
    e.msg([&] {  // D: ref
        e.hdr('D', 7, 7); e.be(new_ref, 8);
    });

    Collect c;
    itch::Counts counts;
    size_t used = itch::parse(e.buf.data(), e.buf.size(), c, &counts);
    CHECK_EQ(used, e.buf.size());
    CHECK_EQ(counts.messages, 9u);
    CHECK_EQ(c.orders.size(), 7u);

    CHECK_EQ(c.events.size(), 1u);
    CHECK_EQ(c.events[0].first, 'O');
    CHECK_EQ(c.events[0].second, 3600ULL * 1000000000ULL * 4);  // 48-bit timestamp
    CHECK_EQ(c.directory.size(), 1u);
    CHECK_EQ(c.directory[0].first, 7);
    CHECK(c.directory[0].second == "AAPL    ");

    const auto& o = c.orders;
    for (auto& m : o) CHECK_EQ(m.stock_locate, 7);
    CHECK(o[0].type == DecodedOrder::Type::Add);
    CHECK_EQ(o[0].order_ref, ref);
    CHECK_EQ(o[0].side, 'S');
    CHECK_EQ(o[0].shares, 300u);
    CHECK_EQ(o[0].price, 1234500u);
    CHECK_EQ(o[0].ticker_key, ticker_to_key("AAPL    "));
    CHECK(o[1].type == DecodedOrder::Type::Add);  // F
    CHECK_EQ(o[1].order_ref, ref + 1);
    CHECK_EQ(o[1].side, 'B');
    CHECK_EQ(o[1].price, 1234400u);
    CHECK(o[2].type == DecodedOrder::Type::Execute);
    CHECK_EQ(o[2].shares, 120u);
    CHECK(o[3].type == DecodedOrder::Type::Execute);  // C
    CHECK_EQ(o[3].shares, 30u);
    CHECK(o[4].type == DecodedOrder::Type::Cancel);
    CHECK_EQ(o[4].order_ref, ref + 1);
    CHECK_EQ(o[4].shares, 40u);
    CHECK(o[5].type == DecodedOrder::Type::Replace);
    CHECK_EQ(o[5].order_ref, ref);
    CHECK_EQ(o[5].new_order_ref, new_ref);
    CHECK_EQ(o[5].shares, 50u);
    CHECK_EQ(o[5].price, 1234600u);
    CHECK(o[6].type == DecodedOrder::Type::Delete);
    CHECK_EQ(o[6].order_ref, new_ref);
}

TEST(parser_length_table_matches_spec) {
    const auto& t = itch::message_lengths();
    size_t known = 0;
    for (int i = 0; i < 256; i++) known += t[i] != 0;
    CHECK_EQ(known, kSpec.size());
    for (auto& [type, len] : kSpec) CHECK_EQ(t[static_cast<uint8_t>(type)], len);
}

TEST(parser_accepts_every_type_and_rejects_wrong_lengths) {
    for (const auto& spec : kSpec) {
        const char type = spec.first;
        const uint16_t len = spec.second;
        if (type == 'A' || type == 'F') continue;  // zero side byte is rejected (tested below)
        Enc ok;
        ok.msg([&] { ok.hdr(type, 1, 0); ok.zeros(len - 11u); });
        Collect c;
        itch::Counts counts;
        CHECK_EQ(itch::parse(ok.buf.data(), ok.buf.size(), c, &counts), ok.buf.size());
        CHECK_EQ(counts.by_type[static_cast<uint8_t>(type)], 1u);

        for (int delta : {-1, +1}) {
            Enc bad;
            bad.msg([&] { bad.hdr(type, 1, 0); bad.zeros(len - 11u + delta); });
            bool threw = false;
            try {
                itch::parse(bad.buf.data(), bad.buf.size(), c);
            } catch (const itch::ParseError&) {
                threw = true;
            }
            if (!threw) FAIL_MSG("type '" << type << "' accepted length " << len + delta);
        }
    }
}

static bool parse_throws(const std::vector<uint8_t>& b, size_t* offset = nullptr) {
    Collect c;
    try {
        itch::parse(b.data(), b.size(), c);
    } catch (const itch::ParseError& e) {
        if (offset) *offset = e.offset();
        return true;
    }
    return false;
}

TEST(parser_rejects_malformed_input) {
    // Unknown type, reported at the offset of its length prefix.
    Enc e;
    e.msg([&] { e.hdr('S', 0, 0); e.u8('O'); });
    size_t at = e.buf.size();
    e.msg([&] { e.hdr('Z', 0, 0); e.zeros(8); });
    size_t off = 0;
    CHECK(parse_throws(e.buf, &off));
    CHECK_EQ(off, at);

    // Truncated message and truncated length prefix.
    Enc t;
    t.msg([&] { t.hdr('D', 1, 0); t.be(5, 8); });
    std::vector<uint8_t> cut(t.buf.begin(), t.buf.end() - 3);
    CHECK(parse_throws(cut));
    CHECK(parse_throws(std::vector<uint8_t>{0x00}));

    // Zero-length message.
    CHECK(parse_throws(std::vector<uint8_t>{0x00, 0x00}));

    // Add with a side that is neither B nor S.
    Enc a;
    a.msg([&] { a.hdr('A', 1, 0); a.be(1, 8); a.u8('Q'); a.be(1, 4); a.raw("AAPL    ", 8); a.be(1, 4); });
    CHECK(parse_throws(a.buf));
}

TEST(parser_partial_tail_mode_stops_before_incomplete_message) {
    Enc e;
    e.msg([&] { e.hdr('D', 1, 0); e.be(5, 8); });
    size_t first = e.buf.size();
    e.msg([&] { e.hdr('D', 1, 0); e.be(6, 8); });
    Collect c;
    size_t used = itch::parse(e.buf.data(), e.buf.size() - 4, c, nullptr, /*allow_partial_tail=*/true);
    CHECK_EQ(used, first);
    CHECK_EQ(c.orders.size(), 1u);
}

// Generated flow -> itch::Writer -> parser must reproduce every wire field,
// and both streams must build identical books.
TEST(writer_parser_roundtrip_generated_flow) {
    OrderFlowGenerator::Config cfg;
    cfg.seed = 5;
    cfg.num_symbols = 200;
    cfg.zipf_s = 1.0;
    OrderFlowGenerator gen(cfg);
    auto flow = gen.generate(200000);

    itch::Writer w;
    w.system_event('O', 0);
    for (size_t s = 0; s < cfg.num_symbols; s++)
        w.stock_directory(OrderFlowGenerator::locate_of(s), OrderFlowGenerator::ticker_name(s).c_str());
    for (size_t i = 0; i < flow.size(); i++) {
        w.order(flow[i], 34200ULL * 1000000000ULL + i, static_cast<unsigned>(i));
        if (i % 1000 == 0) w.raw('P', flow[i].stock_locate, i);  // non-book traffic is skipped
    }
    w.system_event('C', 1);

    Collect c;
    itch::Counts counts;
    CHECK_EQ(itch::parse(w.buf.data(), w.buf.size(), c, &counts), w.buf.size());
    CHECK_EQ(c.orders.size(), flow.size());
    CHECK_EQ(c.directory.size(), cfg.num_symbols);
    CHECK(counts.by_type['F'] > 0 && counts.by_type['A'] > 0);  // both Add encodings used
    CHECK(counts.by_type['C'] > 0 && counts.by_type['E'] > 0);  // both Execute encodings used

    for (size_t i = 0; i < flow.size(); i++) {
        const DecodedOrder &a = flow[i], &b = c.orders[i];
        CHECK(a.type == b.type);
        CHECK_EQ(a.stock_locate, b.stock_locate);
        CHECK_EQ(a.order_ref, b.order_ref);
        switch (a.type) {
            case DecodedOrder::Type::Add:
                CHECK_EQ(a.side, b.side);
                CHECK_EQ(a.price, b.price);
                CHECK_EQ(a.shares, b.shares);
                CHECK_EQ(a.ticker_key, b.ticker_key);
                break;
            case DecodedOrder::Type::Execute:
            case DecodedOrder::Type::Cancel:
                CHECK_EQ(a.shares, b.shares);
                break;
            case DecodedOrder::Type::Replace:
                CHECK_EQ(a.new_order_ref, b.new_order_ref);
                CHECK_EQ(a.price, b.price);
                CHECK_EQ(a.shares, b.shares);
                break;
            case DecodedOrder::Type::Delete:
                break;
        }
    }

    ShardedBookManager x, y;
    for (auto& m : flow) x.apply(m);
    for (auto& m : c.orders) y.apply(m);
    CHECK_EQ(x.live_order_count(), y.live_order_count());
    CHECK_EQ(y.stats().unknown_ref, 0u);
    x.for_each_book([&](uint16_t loc, const OrderBook& bx) {
        const OrderBook* by = y.get_book(loc);
        CHECK(by != nullptr);
        for (char side : {'B', 'S'}) {
            const auto &lx = bx.levels(side), &ly = by->levels(side);
            CHECK_EQ(lx.size(), ly.size());
            for (size_t k = 0; k < lx.size(); k++) {
                CHECK_EQ(lx[k].price, ly[k].price);
                CHECK_EQ(lx[k].total_shares, ly[k].total_shares);
                CHECK_EQ(lx[k].order_count, ly[k].order_count);
            }
        }
    });
}

TEST(mapped_file_parses_like_memory) {
    itch::Writer w;
    w.system_event('O', 0);
    w.add(3, 1, 10, 'B', 100, ticker_to_key("MSFT    "), 4000000);
    w.del(3, 2, 10);
    char path[] = "/tmp/nanoring_itch_XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0);
    CHECK_EQ(write(fd, w.buf.data(), w.buf.size()), static_cast<ssize_t>(w.buf.size()));
    close(fd);
    {
        MappedFile f(path);
        CHECK_EQ(f.size(), w.buf.size());
        Collect c;
        CHECK_EQ(itch::parse(f.data(), f.size(), c), f.size());
        CHECK_EQ(c.orders.size(), 2u);
        CHECK_EQ(c.orders[0].ticker_key, ticker_to_key("MSFT    "));
    }
    unlink(path);
    bool threw = false;
    try {
        MappedFile missing("/nonexistent/nanoring.itch");
    } catch (const std::runtime_error&) {
        threw = true;
    }
    CHECK(threw);
}

TEST(simd_batch_decode_matches_parser) {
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
            e.hdr('A', static_cast<uint16_t>(i % 300 + 1), 0); e.be(ref, 8); e.u8(static_cast<uint8_t>(side)); e.be(shares, 4);
            e.raw(stock, 8); e.be(price, 4);
        });
        std::memcpy(&raw[i], e.buf.data() + e.buf.size() - sizeof(ItchAddOrder), sizeof(ItchAddOrder));
    }
    Collect c;
    itch::parse(e.buf.data(), e.buf.size(), c);
    std::vector<DecodedOrder> b(n);
    CHECK_EQ(SimdDecoder::decode_add_orders_simd(raw.data(), n, b.data()), n);
    for (size_t i = 0; i < n; i++) {
        CHECK_EQ(c.orders[i].order_ref, b[i].order_ref);
        CHECK_EQ(c.orders[i].price, b[i].price);
        CHECK_EQ(c.orders[i].shares, b[i].shares);
        CHECK_EQ(c.orders[i].side, b[i].side);
        CHECK_EQ(c.orders[i].ticker_key, b[i].ticker_key);
        CHECK_EQ(c.orders[i].stock_locate, b[i].stock_locate);
    }
}

int main(int argc, char** argv) { return run_tests(argc, argv); }
