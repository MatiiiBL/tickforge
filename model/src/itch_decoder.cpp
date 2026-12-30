#include "tickforge/itch_decoder.hpp"

namespace tickforge {

namespace {

ItchKind kind_of(char type) {
    switch (type) {
        case 'S': return ItchKind::Sys;
        case 'R': return ItchKind::Dir;
        case 'H': return ItchKind::TradingAction;
        case 'A':
        case 'F': return ItchKind::Add;
        case 'E': return ItchKind::Exec;
        case 'C': return ItchKind::ExecPx;
        case 'X': return ItchKind::Cancel;
        case 'D': return ItchKind::Delete;
        case 'U': return ItchKind::Replace;
        default: return ItchKind::NonBook;
    }
}

std::uint32_t read_u32(Bytes raw, std::size_t offset) {
    return static_cast<std::uint32_t>(read_be<4>(raw, offset));
}

}  // namespace

std::string unpack_symbol(std::uint64_t packed) {
    std::string name;
    for (int shift = 56; shift >= 0; shift -= 8) {
        name.push_back(static_cast<char>((packed >> shift) & 0xFF));
    }
    name.erase(name.find_last_not_of(' ') + 1);
    return name;
}

std::optional<ItchMsg> ItchDecoder::decode(Bytes raw, std::uint64_t seq) {
    if (raw.empty()) {  // Only reachable from raw files: MoldUDP64 rejects zero-length blocks.
        ++stats_.bad_len;
        return std::nullopt;
    }
    const char type = static_cast<char>(raw[0]);
    const std::size_t expected_len = itch_msg_len(type);
    if (expected_len == 0) {
        ++stats_.unknown_type;
        return std::nullopt;
    }
    if (raw.size() != expected_len) {
        ++stats_.bad_len;
        return std::nullopt;
    }

    ItchMsg msg;
    msg.kind = kind_of(type);
    msg.msg_type = type;
    msg.stock_locate = static_cast<std::uint16_t>(read_be<2>(raw, 1));
    msg.tracking_num = static_cast<std::uint16_t>(read_be<2>(raw, 3));
    msg.timestamp_ns = read_be<6>(raw, 5);
    msg.seq = seq;

    switch (msg.kind) {
        case ItchKind::Sys:
            msg.event_code = static_cast<char>(raw[11]);
            break;
        case ItchKind::Dir:
            msg.stock_symbol = read_be<8>(raw, 11);
            break;
        case ItchKind::TradingAction:
            msg.stock_symbol = read_be<8>(raw, 11);
            msg.event_code = static_cast<char>(raw[19]);
            break;
        case ItchKind::Add:
            if (raw[19] != 'B' && raw[19] != 'S') {
                ++stats_.bad_field;
                return std::nullopt;
            }
            msg.has_mpid = type == 'F';
            msg.order_ref = read_be<8>(raw, 11);
            msg.side = raw[19] == 'S' ? Side::Sell : Side::Buy;
            msg.shares = read_u32(raw, 20);
            msg.stock_symbol = read_be<8>(raw, 24);
            msg.price = read_u32(raw, 32);
            break;
        case ItchKind::Exec:
        case ItchKind::Cancel:
            msg.order_ref = read_be<8>(raw, 11);
            msg.shares = read_u32(raw, 19);
            break;
        case ItchKind::ExecPx:
            if (raw[31] != 'Y' && raw[31] != 'N') {
                ++stats_.bad_field;
                return std::nullopt;
            }
            msg.order_ref = read_be<8>(raw, 11);
            msg.shares = read_u32(raw, 19);
            msg.printable = raw[31] == 'Y';
            msg.price = read_u32(raw, 32);  // Execution price, not the resting display price.
            break;
        case ItchKind::Delete:
            msg.order_ref = read_be<8>(raw, 11);
            break;
        case ItchKind::Replace:
            msg.order_ref = read_be<8>(raw, 11);
            msg.new_order_ref = read_be<8>(raw, 19);
            msg.shares = read_u32(raw, 27);
            msg.price = read_u32(raw, 31);
            break;
        case ItchKind::NonBook:
            break;
    }

    ++stats_.decoded;
    ++by_type_[static_cast<std::uint8_t>(type)];
    if (msg.kind == ItchKind::NonBook) {
        ++stats_.nonbook;
    } else if (msg.kind >= ItchKind::Add) {
        ++stats_.book_msg;
    }
    return msg;
}

}  // namespace tickforge
