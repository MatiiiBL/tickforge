// Shared types and constants. Mirrors rtl/include/tf_types_pkg.sv (frozen v1.0).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace tickforge {

using Bytes = std::span<const std::uint8_t>;

inline constexpr std::size_t kNumSymbols = 8;
inline constexpr std::size_t kTopK = 5;
inline constexpr std::size_t kMaxItchLen = 50;
inline constexpr std::size_t kOuchLen = 47;
inline constexpr std::uint32_t kOuchMaxPrice = 1'999'999'900;  // $199,999.9900
inline constexpr std::uint32_t kOuchMaxQty = 999'999;

enum class Side : std::uint8_t { Buy = 0, Sell = 1 };

// Same encoding as tf_itch_kind_e.
enum class ItchKind : std::uint8_t {
    Sys = 0,
    Dir = 1,
    TradingAction = 2,
    Add = 3,
    Exec = 4,
    ExecPx = 5,
    Cancel = 6,
    Delete = 7,
    Replace = 8,
    NonBook = 9,
};

// Same encoding as tf_book_op_e.
enum class BookOp : std::uint8_t { Add = 0, Exec = 1, Cancel = 2, Delete = 3, Replace = 4, Sys = 5 };

// tf_itch_msg_t without rx_ts (the model is not cycle accurate).
struct ItchMsg {
    ItchKind kind = ItchKind::NonBook;
    char msg_type = 0;
    bool has_mpid = false;
    bool printable = false;
    Side side = Side::Buy;
    std::uint16_t stock_locate = 0;
    std::uint16_t tracking_num = 0;
    std::uint64_t timestamp_ns = 0;
    std::uint64_t order_ref = 0;
    std::uint64_t new_order_ref = 0;
    std::uint32_t price = 0;
    std::uint32_t shares = 0;
    std::uint64_t stock_symbol = 0;
    char event_code = 0;
    std::uint64_t seq = 0;
};

// tf_book_cmd_t without rx_ts.
struct BookCmd {
    BookOp op = BookOp::Sys;
    std::uint8_t sym_idx = 0;
    Side side = Side::Buy;
    bool sym_halted = false;
    char msg_type = 0;
    std::uint64_t order_ref = 0;
    std::uint64_t new_order_ref = 0;
    std::uint32_t price = 0;
    std::uint32_t shares = 0;
    std::uint64_t seq = 0;
    std::uint64_t stock_symbol = 0;
    char event_code = 0;
};

struct LevelView {
    bool valid = false;
    std::uint32_t price = 0;
    std::uint32_t qty = 0;
    std::uint16_t order_cnt = 0;
    bool operator==(const LevelView&) const = default;
};

// Index 0 is the best level (L1).
struct Top5 {
    std::array<LevelView, kTopK> bid{};
    std::array<LevelView, kTopK> ask{};
    bool operator==(const Top5&) const = default;
};

// tf_book_update_t without rx_ts.
struct BookUpdate {
    std::uint8_t sym_idx = 0;
    std::uint64_t stock_symbol = 0;
    bool sym_halted = false;
    std::uint64_t seq = 0;
    char msg_type = 0;
    bool bbo_changed = false;
    bool top5_changed = false;
    bool book_degraded = false;
    Top5 top{};
};

// tf_order_req_t without rx_ts.
struct OrderReq {
    std::uint8_t sym_idx = 0;
    std::uint64_t stock_symbol = 0;
    Side side = Side::Buy;
    std::uint32_t qty = 0;
    std::uint32_t price = 0;
    std::uint64_t seq = 0;
};

// tf_hash_order_ref.
constexpr std::uint64_t hash_order_ref(std::uint64_t ref) {
    return ref ^ (ref >> 17) ^ (ref >> 33) ^ (ref >> 49);
}

// tf_itch_msg_len: exact spec length, or 0 for an unknown type.
constexpr std::size_t itch_msg_len(char type) {
    switch (type) {
        case 'S': return 12;
        case 'R': return 39;
        case 'H': return 25;
        case 'Y': return 20;
        case 'L': return 26;
        case 'V': return 35;
        case 'W': return 12;
        case 'K': return 28;
        case 'J': return 35;
        case 'h': return 21;
        case 'A': return 36;
        case 'F': return 40;
        case 'E': return 31;
        case 'C': return 36;
        case 'X': return 23;
        case 'D': return 19;
        case 'U': return 35;
        case 'P': return 44;
        case 'Q': return 40;
        case 'B': return 19;
        case 'I': return 50;
        case 'N': return 20;
        case 'O': return 48;
        default: return 0;
    }
}

inline constexpr std::string_view kItchTypes = "SRHYLVWKJhAFECXDUPQBINO";

// Reads an N-byte big-endian unsigned integer at `offset`. The caller has checked the length.
template <std::size_t N>
constexpr std::uint64_t read_be(Bytes data, std::size_t offset) {
    static_assert(N >= 1 && N <= 8);
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < N; ++i) {
        value = (value << 8) | data[offset + i];
    }
    return value;
}

template <std::size_t N>
constexpr void write_be(std::span<std::uint8_t> out, std::size_t offset, std::uint64_t value) {
    static_assert(N >= 1 && N <= 8);
    for (std::size_t i = 0; i < N; ++i) {
        out[offset + i] = static_cast<std::uint8_t>(value >> (8 * (N - 1 - i)));
    }
}

// Packs a ticker into 8 right-space-padded ASCII bytes, char 0 in the MSB. Extra chars are ignored.
constexpr std::uint64_t pack_symbol(std::string_view name) {
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < 8; ++i) {
        const char c = i < name.size() ? name[i] : ' ';
        value = (value << 8) | static_cast<std::uint8_t>(c);
    }
    return value;
}

// Inverse of pack_symbol, without the trailing padding.
std::string unpack_symbol(std::uint64_t packed);

}  // namespace tickforge
