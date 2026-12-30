#include "tickforge/order_book.hpp"

#include <algorithm>
#include <bit>
#include <limits>
#include <stdexcept>

namespace tickforge {

namespace {

constexpr std::uint64_t kMaxQty = std::numeric_limits<std::uint32_t>::max();

// Smaller key = better price, for both sides.
std::uint32_t rank_key(Side side, std::uint32_t price) {
    return side == Side::Buy ? ~price : price;
}

template <class LevelT>
LevelView view_of(const LevelT& level) {
    return {true, level.price, static_cast<std::uint32_t>(std::min(level.shares, kMaxQty)),
            static_cast<std::uint16_t>(std::min<std::uint32_t>(level.order_cnt, 0xFFFF))};
}

}  // namespace

OrderBook::OrderBook(const Config& config) : config_(config) {
    if (!config.bounded) {
        return;
    }
    if (!std::has_single_bit(config.order_sets) || config.order_ways == 0 || config.level_depth == 0) {
        throw std::invalid_argument("order_sets must be a power of two; order_ways and level_depth must be nonzero");
    }
    slots_.resize(std::size_t{config.order_sets} * config.order_ways);
    for (auto& sides : bounded_levels_) {
        for (auto& levels : sides) {
            levels.reserve(config.level_depth);
        }
    }
}

BookUpdate OrderBook::process(const BookCmd& cmd) {
    ++stats_.cmd;
    switch (cmd.op) {
        case BookOp::Add:
            add_order(cmd.order_ref, cmd.sym_idx, cmd.side, cmd.price, cmd.shares);
            break;
        case BookOp::Exec:  // 'C' also deducts at the resting price; cmd.price is ignored.
        case BookOp::Cancel:
            if (Order* order = find_checked(cmd)) {
                reduce_order(cmd.order_ref, *order, cmd.shares);
            }
            break;
        case BookOp::Delete:
            if (const Order* order = find_checked(cmd)) {
                remove_order(cmd.order_ref, *order);
            }
            break;
        case BookOp::Replace:
            if (const Order* order = find_checked(cmd)) {
                const Order original = *order;
                remove_order(cmd.order_ref, original);
                if (cmd.shares != 0) {  // Zero shares is a legal way to kill the order.
                    add_order(cmd.new_order_ref, original.sym_idx, original.side, cmd.price, cmd.shares);
                }
            }
            break;
        case BookOp::Sys:
            break;
    }

    const Top5 before = top_[cmd.sym_idx];
    const Top5& after = top_[cmd.sym_idx] = snapshot(cmd.sym_idx);
    BookUpdate update;
    update.sym_idx = cmd.sym_idx;
    update.stock_symbol = cmd.stock_symbol;
    update.sym_halted = cmd.sym_halted;
    update.seq = cmd.seq;
    update.msg_type = cmd.msg_type;
    update.bbo_changed = before.bid[0] != after.bid[0] || before.ask[0] != after.ask[0];
    update.top5_changed = before != after;
    update.book_degraded = stats_.book_degraded;
    update.top = after;
    return update;
}

void OrderBook::add_order(std::uint64_t ref, std::uint8_t sym_idx, Side side, std::uint32_t price,
                          std::uint32_t shares) {
    if (shares == 0) {
        ++stats_.zero_qty;
        return;
    }
    if (find_order(ref)) {
        ++stats_.dup_ref;
        stats_.flag_dup_ref = true;
        return;
    }
    if (!insert_order(ref, {sym_idx, side, false, price, shares})) {
        ++stats_.table_full;
        stats_.flag_table_full = true;
        stats_.last_full_ref = ref;
        stats_.book_degraded = true;
        return;
    }
    ++stats_.live_orders;
    stats_.peak_orders = std::max(stats_.peak_orders, stats_.live_orders);
    find_order(ref)->in_levels = level_add(sym_idx, side, price, shares);
    auto& max_levels = max_levels_[sym_idx][static_cast<std::size_t>(side)];
    max_levels = std::max(max_levels, level_count(sym_idx, side));
}

void OrderBook::reduce_order(std::uint64_t ref, Order& order, std::uint32_t shares) {
    if (shares > order.shares) {
        ++stats_.over_exec;
        stats_.flag_over_exec = true;
    }
    if (shares >= order.shares) {
        remove_order(ref, order);
        return;
    }
    order.shares -= shares;
    level_reduce(order, shares, false);
}

void OrderBook::remove_order(std::uint64_t ref, const Order& order) {
    level_reduce(order, order.shares, true);
    erase_order(ref);
    --stats_.live_orders;
}

OrderBook::Order* OrderBook::find_checked(const BookCmd& cmd) {
    Order* order = find_order(cmd.order_ref);
    if (!order) {
        ++stats_.order_miss;
        stats_.flag_order_miss = true;
        return nullptr;
    }
    if (order->sym_idx != cmd.sym_idx) {
        ++stats_.sym_mismatch;
        stats_.flag_sym_mismatch = true;
        return nullptr;
    }
    return order;
}

std::span<OrderBook::Slot> OrderBook::bucket(std::uint64_t ref) {
    const std::size_t set = hash_order_ref(ref) & (config_.order_sets - 1);
    return std::span(slots_).subspan(set * config_.order_ways, config_.order_ways);
}

OrderBook::Order* OrderBook::find_order(std::uint64_t ref) {
    if (!config_.bounded) {
        const auto it = golden_orders_.find(ref);
        return it == golden_orders_.end() ? nullptr : &it->second;
    }
    for (Slot& slot : bucket(ref)) {
        if (slot.valid && slot.ref == ref) {
            return &slot.order;
        }
    }
    return nullptr;
}

bool OrderBook::insert_order(std::uint64_t ref, const Order& order) {
    if (!config_.bounded) {
        golden_orders_.emplace(ref, order);
        return true;
    }
    Slot* free_slot = nullptr;
    bool occupied = false;
    for (Slot& slot : bucket(ref)) {
        if (slot.valid) {
            occupied = true;
        } else if (!free_slot) {
            free_slot = &slot;
        }
    }
    if (!free_slot) {
        return false;
    }
    if (occupied) {
        ++stats_.collision;
    }
    *free_slot = {true, ref, order};
    return true;
}

void OrderBook::erase_order(std::uint64_t ref) {
    if (!config_.bounded) {
        golden_orders_.erase(ref);
        return;
    }
    for (Slot& slot : bucket(ref)) {
        if (slot.valid && slot.ref == ref) {
            slot.valid = false;
            return;
        }
    }
}

bool OrderBook::level_add(std::uint8_t sym_idx, Side side, std::uint32_t price, std::uint32_t shares) {
    const auto side_idx = static_cast<std::size_t>(side);
    if (!config_.bounded) {
        Level& level = golden_levels_[sym_idx][side_idx][rank_key(side, price)];
        level.price = price;
        level.shares += shares;
        ++level.order_cnt;
        if (level.shares > kMaxQty) {
            ++stats_.qty_overflow;
        }
        return true;
    }

    BoundedLevels& levels = bounded_levels_[sym_idx][side_idx];
    const auto it = std::lower_bound(levels.begin(), levels.end(), rank_key(side, price),
                                     [side](const Level& level, std::uint32_t key) {
                                         return rank_key(side, level.price) < key;
                                     });
    if (it != levels.end() && it->price == price) {
        it->shares += shares;
        ++it->order_cnt;
        if (it->shares > kMaxQty) {
            ++stats_.qty_overflow;
            it->shares = kMaxQty;
        }
        return true;
    }
    if (levels.size() == config_.level_depth) {
        stats_.flag_level_overflow = true;
        if (it == levels.end()) {  // Worse than every tracked level: leave the table alone.
            ++stats_.level_overflow;
            return false;
        }
        ++stats_.level_evict;
        stats_.book_degraded = true;
        const auto position = it - levels.begin();
        levels.pop_back();
        levels.insert(levels.begin() + position, {price, shares, 1});
        return true;
    }
    levels.insert(it, {price, shares, 1});
    return true;
}

void OrderBook::level_reduce(const Order& order, std::uint32_t shares, bool order_removed) {
    const auto side_idx = static_cast<std::size_t>(order.side);
    const auto apply = [&](Level& level) {  // Returns whether the level is now empty.
        // A stale order from an evicted price can hold more shares than a re-created level.
        level.shares -= std::min<std::uint64_t>(level.shares, shares);
        level.order_cnt -= order_removed ? 1 : 0;
        return level.order_cnt == 0;
    };

    if (!config_.bounded) {
        GoldenLevels& levels = golden_levels_[order.sym_idx][side_idx];
        const auto it = levels.find(rank_key(order.side, order.price));
        if (it == levels.end()) {
            throw std::logic_error("golden book lost a price level");
        }
        if (apply(it->second)) {
            levels.erase(it);
        }
        return;
    }

    if (!order.in_levels) {
        return;
    }
    BoundedLevels& levels = bounded_levels_[order.sym_idx][side_idx];
    const auto it = std::find_if(levels.begin(), levels.end(),
                                 [&](const Level& level) { return level.price == order.price; });
    if (it == levels.end()) {  // The level was evicted while this order was resting.
        ++stats_.level_miss;
        return;
    }
    if (apply(*it)) {
        levels.erase(it);
    }
}

std::size_t OrderBook::level_count(std::size_t sym_idx, Side side) const {
    const auto side_idx = static_cast<std::size_t>(side);
    return config_.bounded ? bounded_levels_[sym_idx][side_idx].size() : golden_levels_[sym_idx][side_idx].size();
}

Top5 OrderBook::snapshot(std::size_t sym_idx) const {
    Top5 top;
    const auto fill = [&](Side side, std::array<LevelView, kTopK>& out) {
        const auto side_idx = static_cast<std::size_t>(side);
        std::size_t rank = 0;
        if (config_.bounded) {
            for (const Level& level : bounded_levels_[sym_idx][side_idx]) {
                if (rank == kTopK) break;
                out[rank++] = view_of(level);
            }
        } else {
            for (const auto& [key, level] : golden_levels_[sym_idx][side_idx]) {
                if (rank == kTopK) break;
                out[rank++] = view_of(level);
            }
        }
    };
    fill(Side::Buy, top.bid);
    fill(Side::Sell, top.ask);
    return top;
}

}  // namespace tickforge
