#pragma once
#include <cstdint>
#include <cstring>

#pragma pack(push, 1)

struct ItchHeader {
    uint16_t length;
    char message_type;
};

// Type 'A' — Add Order (36 bytes, excluding the 2-byte length prefix)
struct ItchAddOrder {
    char message_type;           // 'A'
    uint16_t stock_locate;
    uint16_t tracking_number;
    uint8_t timestamp[6];
    uint64_t order_ref_num;
    char buy_sell_indicator;
    uint32_t shares;
    char stock[8];
    uint32_t price;              // 4 implied decimal places
};

// Type 'E' — Order Executed (31 bytes)
struct ItchOrderExecuted {
    char message_type;           // 'E'
    uint16_t stock_locate;
    uint16_t tracking_number;
    uint8_t timestamp[6];
    uint64_t order_ref_num;
    uint32_t executed_shares;
    uint64_t match_number;
};

// Type 'D' — Order Delete (19 bytes)
struct ItchOrderDelete {
    char message_type;           // 'D'
    uint16_t stock_locate;
    uint16_t tracking_number;
    uint8_t timestamp[6];
    uint64_t order_ref_num;
};

// Type 'U' — Order Replace (35 bytes)
struct ItchOrderReplace {
    char message_type;           // 'U'
    uint16_t stock_locate;
    uint16_t tracking_number;
    uint8_t timestamp[6];
    uint64_t original_order_ref;
    uint64_t new_order_ref;
    uint32_t shares;
    uint32_t price;
};

#pragma pack(pop)

// Wire sizes from the NASDAQ TotalView-ITCH 5.0 spec. If any of these fire,
// the packed layout no longer matches the protocol.
static_assert(sizeof(ItchAddOrder)      == 36, "ITCH 'A' message must be 36 bytes");
static_assert(sizeof(ItchOrderExecuted) == 31, "ITCH 'E' message must be 31 bytes");
static_assert(sizeof(ItchOrderDelete)   == 19, "ITCH 'D' message must be 19 bytes");
static_assert(sizeof(ItchOrderReplace)  == 35, "ITCH 'U' message must be 35 bytes");

// Canonical internal representation of a book-affecting message.
//   Add      <- 'A', 'F'
//   Execute  <- 'E', 'C'   (reduce resting order by `shares`)
//   Cancel   <- 'X'        (reduce resting order by `shares`)
//   Delete   <- 'D'
//   Replace  <- 'U'        (order_ref -> new_order_ref, new price/shares, same side)
// Fields are ordered to pack into 40 bytes (fits one 64-byte journal slot).
struct DecodedOrder {
    enum class Type : uint8_t { Add = 0, Execute, Cancel, Delete, Replace };
    Type type;
    char side;                // 'B' or 'S' (Add; informational elsewhere)
    uint16_t stock_locate;    // ITCH per-day symbol index; present on every message
    uint32_t shares;
    uint32_t price;           // 4 implied decimal places
    uint64_t order_ref;
    uint64_t new_order_ref;   // only for Replace
    uint64_t ticker_key;      // 8-byte symbol as integer (Add only; 0 otherwise)
};
static_assert(sizeof(DecodedOrder) == 40, "DecodedOrder layout changed");

inline uint64_t ticker_to_key(const char* stock) {
    uint64_t key = 0;
    std::memcpy(&key, stock, 8);
    return key;
}
