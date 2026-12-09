#pragma once
// NASDAQ TotalView-ITCH 5.0: parser and encoder for the binary file format
// (each message preceded by a 2-byte big-endian length).
//
// Parser
//   - Validates every message against the spec length for its type.
//   - Unknown types, wrong lengths and truncated input are errors, never skipped.
//   - Book-affecting messages (A F E C X D U) become DecodedOrder.
//   - Stock Directory (R) and System Event (S) get their own callbacks.
//   - Everything else is validated, counted and otherwise ignored.
//
// Encoder
//   - Writes byte-exact messages so tests and tools can produce ITCH files
//     without the real feed.

#include "itch_messages.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

namespace itch {

// Message length (excluding the 2-byte prefix) by type byte; 0 = not an ITCH 5.0 type.
inline const std::array<uint16_t, 256>& message_lengths() {
    static const std::array<uint16_t, 256> t = [] {
        std::array<uint16_t, 256> a{};
        a['S'] = 12;  // System Event
        a['R'] = 39;  // Stock Directory
        a['H'] = 25;  // Stock Trading Action
        a['Y'] = 20;  // Reg SHO Short Sale Price Test Restricted Indicator
        a['L'] = 26;  // Market Participant Position
        a['V'] = 35;  // MWCB Decline Level
        a['W'] = 12;  // MWCB Status
        a['K'] = 28;  // IPO Quoting Period Update
        a['J'] = 35;  // LULD Auction Collar
        a['h'] = 21;  // Operational Halt
        a['A'] = 36;  // Add Order (no MPID)
        a['F'] = 40;  // Add Order (MPID attribution)
        a['E'] = 31;  // Order Executed
        a['C'] = 36;  // Order Executed With Price
        a['X'] = 23;  // Order Cancel
        a['D'] = 19;  // Order Delete
        a['U'] = 35;  // Order Replace
        a['P'] = 44;  // Trade (non-cross)
        a['Q'] = 40;  // Cross Trade
        a['B'] = 19;  // Broken Trade
        a['I'] = 50;  // NOII
        a['N'] = 20;  // Retail Price Improvement Indicator
        a['O'] = 48;  // Direct Listing with Capital Raise Price Discovery
        return a;
    }();
    return t;
}

class ParseError : public std::runtime_error {
public:
    ParseError(size_t offset, const std::string& what)
        : std::runtime_error("ITCH parse error at byte " + std::to_string(offset) + ": " + what),
          offset_(offset) {}
    size_t offset() const { return offset_; }

private:
    size_t offset_;
};

// ---------- big-endian field access ----------

inline uint16_t be16(const uint8_t* p) { return static_cast<uint16_t>((p[0] << 8) | p[1]); }
inline uint32_t be32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return __builtin_bswap32(v);
}
inline uint64_t be64(const uint8_t* p) {
    uint64_t v;
    std::memcpy(&v, p, 8);
    return __builtin_bswap64(v);
}
inline uint64_t be48(const uint8_t* p) {
    return (static_cast<uint64_t>(be16(p)) << 32) | be32(p + 2);
}

// Common header: type(1) locate(2) tracking(2) timestamp(6) -> payload at +11.
constexpr size_t HDR = 11;

struct Counts {
    std::array<uint64_t, 256> by_type{};
    uint64_t messages = 0;
    uint64_t bytes = 0;
};

// Handler requirements:
//   void on_order(const DecodedOrder&);
//   void on_stock_directory(uint16_t locate, const char* stock8);
//   void on_system_event(char event_code, uint64_t timestamp_ns);
// Returns the number of bytes consumed; throws ParseError on malformed input.
// If `allow_partial_tail`, a truncated final message is left unconsumed
// (for chunked/streaming input) instead of being an error.
template <typename Handler>
size_t parse(const uint8_t* data, size_t len, Handler& h, Counts* counts = nullptr,
             bool allow_partial_tail = false) {
    const auto& lengths = message_lengths();
    size_t off = 0;
    while (off < len) {
        if (len - off < 2) {
            if (allow_partial_tail) break;
            throw ParseError(off, "truncated length prefix");
        }
        uint16_t mlen = be16(data + off);
        if (len - off - 2 < mlen) {
            if (allow_partial_tail) break;
            throw ParseError(off, "truncated message (need " + std::to_string(mlen) + " bytes)");
        }
        if (mlen == 0) throw ParseError(off, "zero-length message");
        const uint8_t* m = data + off + 2;
        uint8_t type = m[0];
        uint16_t expect = lengths[type];
        if (expect == 0)
            throw ParseError(off, std::string("unknown message type 0x") +
                                      "0123456789abcdef"[type >> 4] + "0123456789abcdef"[type & 15]);
        if (mlen != expect)
            throw ParseError(off, std::string("type '") + static_cast<char>(type) + "' has length " +
                                      std::to_string(mlen) + ", spec says " + std::to_string(expect));

        uint16_t locate = be16(m + 1);
        DecodedOrder o{};
        o.stock_locate = locate;
        switch (type) {
            case 'A':
            case 'F':
                o.type = DecodedOrder::Type::Add;
                o.order_ref = be64(m + HDR);
                o.side = static_cast<char>(m[HDR + 8]);
                o.shares = be32(m + HDR + 9);
                std::memcpy(&o.ticker_key, m + HDR + 13, 8);
                o.price = be32(m + HDR + 21);
                if (o.side != 'B' && o.side != 'S') throw ParseError(off, "Add with invalid side");
                h.on_order(o);
                break;
            case 'E':
            case 'C':  // execution price (C) does not change the resting order's price
                o.type = DecodedOrder::Type::Execute;
                o.order_ref = be64(m + HDR);
                o.shares = be32(m + HDR + 8);
                h.on_order(o);
                break;
            case 'X':
                o.type = DecodedOrder::Type::Cancel;
                o.order_ref = be64(m + HDR);
                o.shares = be32(m + HDR + 8);
                h.on_order(o);
                break;
            case 'D':
                o.type = DecodedOrder::Type::Delete;
                o.order_ref = be64(m + HDR);
                h.on_order(o);
                break;
            case 'U':
                o.type = DecodedOrder::Type::Replace;
                o.order_ref = be64(m + HDR);
                o.new_order_ref = be64(m + HDR + 8);
                o.shares = be32(m + HDR + 16);
                o.price = be32(m + HDR + 20);
                h.on_order(o);
                break;
            case 'R':
                h.on_stock_directory(locate, reinterpret_cast<const char*>(m + HDR));
                break;
            case 'S':
                h.on_system_event(static_cast<char>(m[HDR]), be48(m + 5));
                break;
            default:
                break;  // valid, not book-affecting
        }
        if (counts) {
            counts->by_type[type]++;
            counts->messages++;
        }
        off += 2 + mlen;
    }
    if (counts) counts->bytes += off;
    return off;
}

// ---------- encoder ----------

class Writer {
public:
    std::vector<uint8_t> buf;

    // Raw message of the given type with an all-zero body (correct length).
    // Used for non-book types and for malformed-input tests.
    void raw(char type, uint16_t locate = 0, uint64_t ts = 0) {
        uint16_t n = message_lengths()[static_cast<uint8_t>(type)];
        if (n == 0) throw std::invalid_argument("not an ITCH type");
        begin(type, locate, ts, n);
        buf.resize(buf.size() + (n - HDR), 0);
    }

    void system_event(char code, uint64_t ts) {
        begin('S', 0, ts, 12);
        u8(static_cast<uint8_t>(code));
    }

    void stock_directory(uint16_t locate, const char* stock8, uint64_t ts = 0) {
        begin('R', locate, ts, 39);
        bytes(stock8, 8);
        u8('Q');                // market category: NASDAQ Global Select
        u8('N');                // financial status: normal
        be(100, 4);             // round lot size
        u8('N');                // round lots only
        u8('C');                // issue classification: common
        bytes("  ", 2);         // issue subtype
        u8('P');                // authenticity: production
        u8('N');                // short sale threshold
        u8('N');                // IPO flag
        u8('1');                // LULD reference price tier
        u8('N');                // ETP flag
        be(0, 4);               // ETP leverage factor
        u8('N');                // inverse indicator
    }

    void add(uint16_t locate, uint64_t ts, uint64_t ref, char side, uint32_t shares,
             uint64_t ticker_key, uint32_t price, const char* mpid = nullptr) {
        begin(mpid ? 'F' : 'A', locate, ts, mpid ? 40 : 36);
        be(ref, 8);
        u8(static_cast<uint8_t>(side));
        be(shares, 4);
        bytes(reinterpret_cast<const char*>(&ticker_key), 8);
        be(price, 4);
        if (mpid) bytes(mpid, 4);
    }

    void executed(uint16_t locate, uint64_t ts, uint64_t ref, uint32_t shares, uint64_t match) {
        begin('E', locate, ts, 31);
        be(ref, 8);
        be(shares, 4);
        be(match, 8);
    }

    void executed_with_price(uint16_t locate, uint64_t ts, uint64_t ref, uint32_t shares,
                             uint64_t match, uint32_t exec_price) {
        begin('C', locate, ts, 36);
        be(ref, 8);
        be(shares, 4);
        be(match, 8);
        u8('Y');  // printable
        be(exec_price, 4);
    }

    void cancel(uint16_t locate, uint64_t ts, uint64_t ref, uint32_t shares) {
        begin('X', locate, ts, 23);
        be(ref, 8);
        be(shares, 4);
    }

    void del(uint16_t locate, uint64_t ts, uint64_t ref) {
        begin('D', locate, ts, 19);
        be(ref, 8);
    }

    void replace(uint16_t locate, uint64_t ts, uint64_t ref, uint64_t new_ref, uint32_t shares,
                 uint32_t price) {
        begin('U', locate, ts, 35);
        be(ref, 8);
        be(new_ref, 8);
        be(shares, 4);
        be(price, 4);
    }

    // Encode a DecodedOrder as the corresponding wire message. `variant`
    // picks between equivalent encodings (A/F, E/C) so both get exercised.
    void order(const DecodedOrder& o, uint64_t ts, unsigned variant = 0) {
        switch (o.type) {
            case DecodedOrder::Type::Add:
                add(o.stock_locate, ts, o.order_ref, o.side, o.shares, o.ticker_key, o.price,
                    (variant & 1) ? "MPID" : nullptr);
                break;
            case DecodedOrder::Type::Execute:
                if (variant & 1) executed_with_price(o.stock_locate, ts, o.order_ref, o.shares, ts, o.price);
                else executed(o.stock_locate, ts, o.order_ref, o.shares, ts);
                break;
            case DecodedOrder::Type::Cancel:
                cancel(o.stock_locate, ts, o.order_ref, o.shares);
                break;
            case DecodedOrder::Type::Delete:
                del(o.stock_locate, ts, o.order_ref);
                break;
            case DecodedOrder::Type::Replace:
                replace(o.stock_locate, ts, o.order_ref, o.new_order_ref, o.shares, o.price);
                break;
        }
    }

private:
    void u8(uint8_t v) { buf.push_back(v); }
    void be(uint64_t v, int n) {
        for (int i = n - 1; i >= 0; i--) buf.push_back(static_cast<uint8_t>(v >> (8 * i)));
    }
    void bytes(const char* p, size_t n) { buf.insert(buf.end(), p, p + n); }
    void begin(char type, uint16_t locate, uint64_t ts, uint16_t len) {
        be(len, 2);
        u8(static_cast<uint8_t>(type));
        be(locate, 2);
        be(0, 2);   // tracking number
        be(ts, 6);  // nanoseconds since midnight
    }
};

}  // namespace itch
