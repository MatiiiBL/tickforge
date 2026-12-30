// Imbalance strategy, pre-trade risk gate and OUCH 5.0 encoder.
// Mirrors tf_strategy, tf_risk_check and tf_ouch_encoder (docs/architecture.md 4.8 - 4.10).
//
// Simulation only: nothing here connects to a broker or an exchange.
//
// `cycle` is the RTL's cycle_cnt widened to 64 bits; it must not decrease between calls.
#pragma once

#include <array>
#include <cstdint>
#include <optional>

#include "tickforge/types.hpp"

namespace tickforge {

class Strategy {
public:
    struct Config {
        bool enabled = false;
        bool halt_on_degraded = true;
        bool eval_on_any = false;
        bool edge_only = true;
        bool aggressive = true;
        std::uint8_t imb_num = 1;
        std::uint8_t imb_den = 2;
        std::uint32_t min_depth = 100;
        std::uint32_t max_spread = 10'000;
        std::uint32_t order_qty = 100;
        std::uint32_t cooldown_cycles = 0;
        bool hw_exact = false;  // Latch cooldown duration at fire time, matching tf_strategy.
    };

    struct Stats {
        std::uint64_t eval = 0;           // Updates evaluated while enabled
        std::uint64_t buy_sig = 0;        // Buy orders emitted
        std::uint64_t sell_sig = 0;       // Sell orders emitted
        std::uint64_t cooldown_skip = 0;  // Orders suppressed only by the cooldown

        template <class F>
        void visit(F&& f) const {
            f("stat_eval_cnt", eval);
            f("stat_buy_sig_cnt", buy_sig);
            f("stat_sell_sig_cnt", sell_sig);
            f("stat_cooldown_skip_cnt", cooldown_skip);
        }
    };

    explicit Strategy(const Config& config) : config_(config) {}

    std::optional<OrderReq> evaluate(const BookUpdate& update, std::uint64_t cycle);
    void set_cooldown_cycles(std::uint32_t cycles) { config_.cooldown_cycles = cycles; }

    const Stats& stats() const { return stats_; }

private:
    std::optional<Side> signal(const BookUpdate& update) const;
    void advance_cooldowns(std::uint64_t cycle);

    struct SymbolState {
        std::optional<Side> last_signal;
        std::optional<std::uint32_t> last_fire_cycle;
        std::uint32_t cd_left = 0;  // Remaining cycles in hw_exact mode
    };
    Config config_;
    std::array<SymbolState, kNumSymbols> state_{};
    bool has_cycle_ = false;
    std::uint64_t last_cycle_ = 0;
    Stats stats_;
};

// Rejection bitmask, same bit positions as TF_REJ_*_BIT.
inline constexpr std::uint8_t kRejKill = 1u << 0;
inline constexpr std::uint8_t kRejSize = 1u << 1;
inline constexpr std::uint8_t kRejPos = 1u << 2;
inline constexpr std::uint8_t kRejPrice = 1u << 3;
inline constexpr std::uint8_t kRejRate = 1u << 4;

class RiskCheck {
public:
    static constexpr std::size_t kRateSlots = 16;

    struct Config {
        std::uint32_t max_order_qty = 1'000;
        std::uint32_t max_pos = 10'000;
        std::array<std::uint32_t, kNumSymbols> price_min{};
        std::array<std::uint32_t, kNumSymbols> price_max = filled(kOuchMaxPrice);
        bool rate_en = true;
        std::uint8_t max_orders_per_win = 16;
        std::uint32_t rate_window_cycles = 125'000;
        // Clamp max_pos to INT32_MAX, wrap cycle to 32 bits, clear ring on window=0, and expire
        // via O(1) FIFO-head ring matching tf_risk_check.
        bool hw_exact = false;

        static constexpr std::array<std::uint32_t, kNumSymbols> filled(std::uint32_t value) {
            std::array<std::uint32_t, kNumSymbols> out{};
            out.fill(value);
            return out;
        }
    };

    struct Stats {
        std::uint64_t pass = 0;
        std::uint64_t reject = 0;
        std::uint64_t rej_kill = 0;
        std::uint64_t rej_size = 0;
        std::uint64_t rej_pos = 0;
        std::uint64_t rej_price = 0;
        std::uint64_t rej_rate = 0;

        template <class F>
        void visit(F&& f) const {
            f("stat_pass_cnt", pass);
            f("stat_reject_cnt", reject);
            f("stat_rej_kill_cnt", rej_kill);
            f("stat_rej_size_cnt", rej_size);
            f("stat_rej_pos_cnt", rej_pos);
            f("stat_rej_price_cnt", rej_price);
            f("stat_rej_rate_cnt", rej_rate);
        }
    };

    explicit RiskCheck(const Config& config) : config_(config) {}

    // Returns the reject bitmask; 0 means the order passed and its full quantity was booked.
    std::uint8_t check(const OrderReq& req, std::uint64_t cycle);

    // cfg_kill_switch. Raising it latches the kill until clear_kill().
    void set_kill_switch(bool on);
    // cfg_kill_clear. Ignored while the external switch is still on.
    void clear_kill();
    void set_rate_config(bool rate_en, std::uint8_t max_orders_per_win, std::uint32_t rate_window_cycles,
                         std::optional<std::uint64_t> cycle = std::nullopt);

    bool kill_latched() const { return kill_latched_; }
    std::int64_t position(std::size_t sym_idx) const { return position_[sym_idx]; }
    std::size_t rate_ring_count() const { return config_.hw_exact ? rate_count_ : kRateSlots; }
    const Stats& stats() const { return stats_; }

private:
    void replay_rate_edges_before(std::uint64_t cycle);

    Config config_;
    bool kill_switch_ = false;
    bool kill_latched_ = false;
    std::array<std::int64_t, kNumSymbols> position_{};
    std::array<std::optional<std::uint64_t>, kRateSlots> emitted_{};  // Legacy ring of emission cycles
    std::size_t next_slot_ = 0;
    std::array<std::uint32_t, kRateSlots> rate_ring_{};  // hw_exact FIFO ring of 32-bit cycles
    std::size_t rate_head_ = 0;
    std::size_t rate_tail_ = 0;
    std::size_t rate_count_ = 0;
    bool has_rate_cycle_ = false;
    std::uint32_t last_rate_cycle_ = 0;
    std::uint64_t last_rate_cycle64_ = 0;
    Stats stats_;
};

using OuchBytes = std::array<std::uint8_t, kOuchLen>;

class OuchEncoder {
public:
    struct Stats {
        std::uint64_t tx_order = 0;
        std::uint32_t last_user_ref = 0;
        bool flag_ref_exhausted = false;

        template <class F>
        void visit(F&& f) const {
            f("stat_tx_order_cnt", tx_order);
            f("last_user_ref", std::uint64_t{last_user_ref});
            f("flag_ref_exhausted", std::uint64_t{flag_ref_exhausted});
        }
    };

    explicit OuchEncoder(char time_in_force = '0', std::uint32_t first_user_ref = 1, bool hw_exact = false)
        : time_in_force_(time_in_force), next_user_ref_(first_user_ref), hw_exact_(hw_exact) {}

    // Returns the 47-byte Enter Order, or nullopt once UserRefNum has reached 0xFFFFFFFF.
    // In hw_exact mode, flag_ref_exhausted latches immediately when 0xFFFFFFFE is accepted.
    std::optional<OuchBytes> encode(const OrderReq& req);

    const Stats& stats() const { return stats_; }

private:
    char time_in_force_;
    std::uint32_t next_user_ref_;
    bool hw_exact_;
    Stats stats_;
};

}  // namespace tickforge
