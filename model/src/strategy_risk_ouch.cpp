#include "tickforge/strategy_risk_ouch.hpp"

#include <algorithm>

namespace tickforge {

// Conditions 2-7 of docs/architecture.md 4.8. Integer cross-multiply, no division.
std::optional<Side> Strategy::signal(const BookUpdate& update) const {
    const LevelView& bid = update.top.bid[0];
    const LevelView& ask = update.top.ask[0];
    if (update.sym_halted || (config_.halt_on_degraded && update.book_degraded)) {
        return std::nullopt;
    }
    if (!bid.valid || !ask.valid || ask.price <= bid.price || ask.price - bid.price > config_.max_spread) {
        return std::nullopt;
    }
    const std::uint64_t total = std::uint64_t{bid.qty} + ask.qty;
    if (total < config_.min_depth || bid.qty == ask.qty) {
        return std::nullopt;
    }
    const bool buy = bid.qty > ask.qty;
    const std::uint64_t diff = buy ? bid.qty - ask.qty : ask.qty - bid.qty;
    if (diff * config_.imb_den < total * config_.imb_num) {
        return std::nullopt;
    }
    return buy ? Side::Buy : Side::Sell;
}

void Strategy::advance_cooldowns(std::uint64_t cycle) {
    if (!has_cycle_) {
        has_cycle_ = true;
        last_cycle_ = cycle;
        return;
    }
    const std::uint64_t elapsed = (cycle >= last_cycle_)
                                      ? (cycle - last_cycle_)
                                      : std::uint64_t{static_cast<std::uint32_t>(cycle) -
                                                      static_cast<std::uint32_t>(last_cycle_)};
    last_cycle_ = cycle;
    for (auto& sym : state_) {
        sym.cd_left = elapsed >= sym.cd_left ? 0 : sym.cd_left - static_cast<std::uint32_t>(elapsed);
    }
}

std::optional<OrderReq> Strategy::evaluate(const BookUpdate& update, std::uint64_t cycle) {
    if (config_.hw_exact) {
        advance_cooldowns(cycle);
    }
    if (!config_.enabled || !(update.bbo_changed || config_.eval_on_any)) {
        return std::nullopt;
    }
    ++stats_.eval;
    SymbolState& state = state_[update.sym_idx];
    const std::optional<Side> side = signal(update);
    const bool is_edge = side != state.last_signal;
    state.last_signal = side;
    if (!side || (config_.edge_only && !is_edge)) {
        return std::nullopt;
    }
    if (config_.hw_exact) {
        // Matches tf_strategy's cd_left_q countdown latched at fire time.
        if (config_.cooldown_cycles != 0 && state.cd_left != 0) {
            ++stats_.cooldown_skip;
            return std::nullopt;
        }
        if (config_.cooldown_cycles > 1) {
            state.cd_left = config_.cooldown_cycles;
        }
    } else {
        // 32-bit modular subtraction. A symbol that never fired has no cooldown.
        const auto now = static_cast<std::uint32_t>(cycle);
        if (config_.cooldown_cycles != 0 && state.last_fire_cycle &&
            now - *state.last_fire_cycle < config_.cooldown_cycles) {
            ++stats_.cooldown_skip;
            return std::nullopt;
        }
        state.last_fire_cycle = now;
    }

    const bool buy = *side == Side::Buy;
    ++(buy ? stats_.buy_sig : stats_.sell_sig);
    OrderReq req;
    req.sym_idx = update.sym_idx;
    req.stock_symbol = update.stock_symbol;
    req.side = *side;
    req.qty = config_.order_qty;
    req.price = buy == config_.aggressive ? update.top.ask[0].price : update.top.bid[0].price;
    req.seq = update.seq;
    return req;
}

void RiskCheck::set_kill_switch(bool on) {
    kill_switch_ = on;
    kill_latched_ = kill_latched_ || on;
}

void RiskCheck::clear_kill() {
    if (!kill_switch_) {
        kill_latched_ = false;
    }
}

void RiskCheck::replay_rate_edges_before(std::uint64_t cycle) {
    if (config_.rate_window_cycles == 0) {
        rate_head_ = 0;
        rate_tail_ = 0;
        rate_count_ = 0;
        return;
    }
    if (!has_rate_cycle_ || rate_count_ == 0) {
        return;
    }
    const auto now = static_cast<std::uint32_t>(cycle);
    std::uint64_t advance = 0;
    if (cycle > last_rate_cycle64_) {
        advance = cycle - last_rate_cycle64_;
    } else if (cycle == last_rate_cycle64_) {
        return;
    } else {
        // Handle 32-bit wrapped callers that reset the upper 32 bits to 0.
        advance = static_cast<std::uint32_t>(now - last_rate_cycle_);
        if (advance == 0) {
            return;
        }
    }
    // Any entry older than window + kRateSlots cycles has definitely been popped in RTL,
    // including across idle gaps exceeding 2^32 cycles.
    if (advance >= std::uint64_t{config_.rate_window_cycles} + kRateSlots) {
        rate_head_ = 0;
        rate_tail_ = 0;
        rate_count_ = 0;
        return;
    }
    const std::uint64_t gap_edges = advance - 1;
    const std::uint64_t steps = std::min<std::uint64_t>(gap_edges, kRateSlots);
    // Replay only edges strictly between last_rate_cycle64_ and `cycle` so no edge runs twice.
    for (std::uint64_t rem = steps; rem > 0 && rate_count_ > 0; --rem) {
        const std::uint32_t edge = static_cast<std::uint32_t>(now - static_cast<std::uint32_t>(rem));
        if (static_cast<std::uint32_t>(edge - rate_ring_[rate_head_]) >= config_.rate_window_cycles) {
            rate_head_ = (rate_head_ + 1) % kRateSlots;
            --rate_count_;
        }
    }
}

void RiskCheck::set_rate_config(bool rate_en, std::uint8_t max_orders_per_win, std::uint32_t rate_window_cycles,
                                std::optional<std::uint64_t> cycle) {
    if (config_.hw_exact && cycle) {
        replay_rate_edges_before(*cycle);
        if (!has_rate_cycle_ || *cycle > last_rate_cycle64_) {
            if (has_rate_cycle_ && *cycle > 0) {
                last_rate_cycle64_ = *cycle - 1;
                last_rate_cycle_ = static_cast<std::uint32_t>(*cycle - 1);
            }
        }
    }
    config_.rate_en = rate_en;
    config_.max_orders_per_win = max_orders_per_win;
    config_.rate_window_cycles = rate_window_cycles;
    if (config_.hw_exact && rate_window_cycles == 0) {
        rate_head_ = 0;
        rate_tail_ = 0;
        rate_count_ = 0;
    }
}

std::uint8_t RiskCheck::check(const OrderReq& req, std::uint64_t cycle) {
    std::uint8_t reason = 0;
    const auto reject_if = [&](bool failed, std::uint8_t bit, std::uint64_t& counter) {
        if (failed) {
            reason |= bit;
            ++counter;
        }
    };

    reject_if(kill_switch_ || kill_latched_, kRejKill, stats_.rej_kill);
    reject_if(req.qty == 0 || req.qty > config_.max_order_qty || req.qty > kOuchMaxQty, kRejSize, stats_.rej_size);

    const std::int64_t limit = (config_.hw_exact && config_.max_pos > 0x7FFF'FFFFu)
                                   ? std::int64_t{0x7FFF'FFFF}
                                   : std::int64_t{config_.max_pos};
    const std::int64_t delta = req.side == Side::Sell ? -std::int64_t{req.qty} : std::int64_t{req.qty};
    const std::int64_t next_pos = position_[req.sym_idx] + delta;
    reject_if(next_pos > limit || next_pos < -limit, kRejPos, stats_.rej_pos);

    reject_if(req.price == 0 || req.price > kOuchMaxPrice || req.price < config_.price_min[req.sym_idx] ||
                  req.price > config_.price_max[req.sym_idx],
              kRejPrice, stats_.rej_price);

    if (config_.hw_exact) {
        const auto now = static_cast<std::uint32_t>(cycle);
        const bool win_nonzero = config_.rate_window_cycles != 0;
        const bool same_cycle = has_rate_cycle_ && (cycle == last_rate_cycle64_);
        replay_rate_edges_before(cycle);
        const bool oldest_expired =
            win_nonzero && rate_count_ != 0 &&
            static_cast<std::uint32_t>(now - rate_ring_[rate_head_]) >= config_.rate_window_cycles;
        const std::size_t eff_rate_cnt = !win_nonzero ? 0 : (oldest_expired ? rate_count_ - 1 : rate_count_);
        reject_if(config_.rate_en && (!win_nonzero || config_.max_orders_per_win == 0 ||
                                      eff_rate_cnt >= config_.max_orders_per_win),
                  kRejRate, stats_.rej_rate);

        has_rate_cycle_ = true;
        last_rate_cycle_ = now;
        last_rate_cycle64_ = cycle;

        if (reason != 0) {
            if (!same_cycle && win_nonzero && oldest_expired) {
                rate_head_ = (rate_head_ + 1) % kRateSlots;
                --rate_count_;
            }
            ++stats_.reject;
            return reason;
        }
        ++stats_.pass;
        position_[req.sym_idx] = next_pos;
        if (win_nonzero) {
            const bool rate_overwrite = !oldest_expired && rate_count_ == kRateSlots;
            if ((!same_cycle && oldest_expired) || rate_overwrite) {
                rate_head_ = (rate_head_ + 1) % kRateSlots;
                --rate_count_;
            }
            rate_ring_[rate_tail_] = now;
            rate_tail_ = (rate_tail_ + 1) % kRateSlots;
            ++rate_count_;
        }
        return 0;
    }

    const auto in_window = std::count_if(emitted_.begin(), emitted_.end(), [&](const auto& emitted) {
        return emitted && cycle - *emitted < config_.rate_window_cycles;
    });
    reject_if(config_.rate_en && (config_.rate_window_cycles == 0 || config_.max_orders_per_win == 0 ||
                                  in_window >= config_.max_orders_per_win),
              kRejRate, stats_.rej_rate);

    if (reason != 0) {
        ++stats_.reject;
        return reason;
    }
    ++stats_.pass;
    position_[req.sym_idx] = next_pos;
    emitted_[next_slot_] = cycle;
    next_slot_ = (next_slot_ + 1) % kRateSlots;
    return 0;
}

std::optional<OuchBytes> OuchEncoder::encode(const OrderReq& req) {
    if ((hw_exact_ && stats_.flag_ref_exhausted) || next_user_ref_ == 0xFFFF'FFFF) {
        stats_.flag_ref_exhausted = true;
        return std::nullopt;
    }
    const std::uint32_t user_ref = next_user_ref_++;
    ++stats_.tx_order;
    stats_.last_user_ref = user_ref;
    if (hw_exact_ && user_ref == 0xFFFF'FFFE) {
        stats_.flag_ref_exhausted = true;
    }

    OuchBytes out{};  // Zero fill covers the empty appendage length at offset 45.
    out[0] = 'O';
    write_be<4>(out, 1, user_ref);
    out[5] = req.side == Side::Sell ? 'S' : 'B';
    write_be<4>(out, 6, req.qty);
    write_be<8>(out, 10, req.stock_symbol);
    write_be<8>(out, 18, req.price);
    out[26] = static_cast<std::uint8_t>(time_in_force_);
    out[27] = 'Y';  // Display
    out[28] = 'P';  // Capacity: principal
    out[29] = 'N';  // InterMarket Sweep Eligibility
    out[30] = 'N';  // CrossType: continuous market
    out[31] = 'T';
    out[32] = 'F';
    for (std::size_t digit = 0; digit < 12; ++digit) {
        const std::uint64_t nibble = (std::uint64_t{user_ref} >> (4 * (11 - digit))) & 0xF;
        out[33 + digit] = static_cast<std::uint8_t>("0123456789ABCDEF"[nibble]);
    }
    return out;
}

}  // namespace tickforge
