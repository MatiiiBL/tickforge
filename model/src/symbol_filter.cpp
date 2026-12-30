#include "tickforge/symbol_filter.hpp"

namespace tickforge {

namespace {

BookOp op_of(ItchKind kind) {
    switch (kind) {
        case ItchKind::Add: return BookOp::Add;
        case ItchKind::Exec:
        case ItchKind::ExecPx: return BookOp::Exec;
        case ItchKind::Cancel: return BookOp::Cancel;
        case ItchKind::Delete: return BookOp::Delete;
        case ItchKind::Replace: return BookOp::Replace;
        default: return BookOp::Sys;
    }
}

}  // namespace

SymbolFilter::SymbolFilter(const Config& config) : config_(config) {
    stats_.halted = config.assume_trading_default ? 0x00 : 0xFF;
    for (std::size_t i = 0; i < kNumSymbols; ++i) {
        if (config.slots[i].static_locate) {
            locate_[i] = *config.slots[i].static_locate;
            stats_.locate_valid |= static_cast<std::uint8_t>(1u << i);
        }
    }
}

std::optional<std::size_t> SymbolFilter::find_by_name(std::uint64_t name) const {
    for (std::size_t i = 0; i < kNumSymbols; ++i) {
        if (config_.slots[i].enabled && config_.slots[i].name == name) {
            return i;
        }
    }
    return std::nullopt;
}

std::optional<std::size_t> SymbolFilter::find_by_locate(std::uint16_t locate) const {
    for (std::size_t i = 0; i < kNumSymbols; ++i) {
        if (config_.slots[i].enabled && ((stats_.locate_valid >> i) & 1) && locate_[i] == locate) {
            return i;
        }
    }
    return std::nullopt;
}

std::optional<BookCmd> SymbolFilter::process(const ItchMsg& msg) {
    std::size_t slot = 0;
    switch (msg.kind) {
        case ItchKind::NonBook:
            ++stats_.filtered;
            return std::nullopt;
        case ItchKind::Dir:
            if (const auto match = find_by_name(msg.stock_symbol)) {
                locate_[*match] = msg.stock_locate;
                stats_.locate_valid |= static_cast<std::uint8_t>(1u << *match);
                ++stats_.dir_bind;
            } else {
                ++stats_.filtered;
            }
            return std::nullopt;
        case ItchKind::TradingAction:
            if (const auto match = find_by_locate(msg.stock_locate)) {
                const auto bit = static_cast<std::uint8_t>(1u << *match);
                stats_.halted = static_cast<std::uint8_t>(msg.event_code != 'T' ? stats_.halted | bit
                                                                               : stats_.halted & ~bit);
            } else {
                ++stats_.filtered;
            }
            return std::nullopt;
        case ItchKind::Sys:  // Not tied to a stock: carries slot 0 so the update stays consistent.
            stats_.last_sys_event = msg.event_code;
            break;
        default: {
            const auto match = find_by_locate(msg.stock_locate);
            if (!match) {
                ++stats_.filtered;
                return std::nullopt;
            }
            slot = *match;
            break;
        }
    }

    ++stats_.pass;
    BookCmd cmd;
    cmd.op = op_of(msg.kind);
    cmd.sym_idx = static_cast<std::uint8_t>(slot);
    cmd.side = msg.side;
    cmd.sym_halted = (msg.kind == ItchKind::Sys) ? false : halted(slot);
    cmd.msg_type = msg.msg_type;
    cmd.order_ref = msg.order_ref;
    cmd.new_order_ref = msg.new_order_ref;
    cmd.price = msg.price;
    cmd.shares = msg.shares;
    cmd.seq = msg.seq;
    cmd.stock_symbol = (msg.kind == ItchKind::Sys) ? 0 : config_.slots[slot].name;
    cmd.event_code = msg.event_code;
    return cmd;
}

}  // namespace tickforge
