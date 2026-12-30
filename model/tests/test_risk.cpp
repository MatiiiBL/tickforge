#include "test_util.hpp"
#include "tickforge/strategy_risk_ouch.hpp"

using namespace tickforge;

namespace {

OrderReq order(Side side, std::uint32_t qty, std::uint32_t price = 1000, std::uint8_t sym = 0) {
    OrderReq req;
    req.sym_idx = sym;
    req.side = side;
    req.qty = qty;
    req.price = price;
    return req;
}

RiskCheck::Config relaxed() {
    RiskCheck::Config config;
    config.max_order_qty = 0xFFFF'FFFF;
    config.max_pos = 0xFFFF'FFFF;
    config.rate_en = false;
    return config;
}

constexpr Side B = Side::Buy;
constexpr Side S = Side::Sell;

}  // namespace

TEST(risk, size) {
    auto config = relaxed();
    CHECK_EQ(RiskCheck(config).check(order(B, 0), 0), kRejSize);
    CHECK_EQ(RiskCheck(config).check(order(B, 999'999), 0), 0);
    CHECK_EQ(RiskCheck(config).check(order(B, 1'000'000), 0), kRejSize);  // OUCH limit, whatever the config.
    config.max_order_qty = 100;
    CHECK_EQ(RiskCheck(config).check(order(B, 100), 0), 0);
    CHECK_EQ(RiskCheck(config).check(order(B, 101), 0), kRejSize);
}

TEST(risk, position_is_symmetric_and_per_symbol) {
    auto config = relaxed();
    config.max_pos = 250;
    RiskCheck risk(config);
    CHECK_EQ(risk.check(order(B, 250), 0), 0);
    CHECK_EQ(risk.check(order(B, 1), 0), kRejPos);
    CHECK_EQ(risk.position(0), 250);  // Rejected orders do not move the position.
    CHECK_EQ(risk.check(order(S, 500), 0), 0);
    CHECK_EQ(risk.position(0), -250);
    CHECK_EQ(risk.check(order(S, 1), 0), kRejPos);
    CHECK_EQ(risk.check(order(S, 250, 1000, 7), 0), 0);
    CHECK_EQ(risk.position(7), -250);
}

TEST(risk, price_band) {
    auto config = relaxed();
    CHECK_EQ(RiskCheck(config).check(order(B, 1, 0), 0), kRejPrice);
    CHECK_EQ(RiskCheck(config).check(order(B, 1, 1'999'999'900), 0), 0);
    CHECK_EQ(RiskCheck(config).check(order(B, 1, 1'999'999'901), 0), kRejPrice);
    config.price_max.fill(0xFFFF'FFFF);
    CHECK_EQ(RiskCheck(config).check(order(B, 1, 2'000'000'000), 0), kRejPrice);  // OUCH limit still holds.
    config.price_min[2] = 500;
    config.price_max[2] = 600;
    CHECK_EQ(RiskCheck(config).check(order(B, 1, 499, 2), 0), kRejPrice);
    CHECK_EQ(RiskCheck(config).check(order(B, 1, 500, 2), 0), 0);
    CHECK_EQ(RiskCheck(config).check(order(B, 1, 600, 2), 0), 0);
    CHECK_EQ(RiskCheck(config).check(order(B, 1, 601, 2), 0), kRejPrice);
    CHECK_EQ(RiskCheck(config).check(order(B, 1, 499, 1), 0), 0);
}

TEST(risk, sliding_rate_window) {
    auto config = relaxed();
    config.rate_en = true;
    config.max_orders_per_win = 2;
    config.rate_window_cycles = 100;
    RiskCheck risk(config);
    CHECK_EQ(risk.check(order(B, 1), 0), 0);
    CHECK_EQ(risk.check(order(B, 1), 50), 0);
    CHECK_EQ(risk.check(order(B, 1), 99), kRejRate);
    CHECK_EQ(risk.check(order(B, 1), 100), 0);  // The order at cycle 0 just expired.
    CHECK_EQ(risk.check(order(B, 1), 149), kRejRate);
    CHECK_EQ(risk.check(order(B, 1), 150), 0);
    CHECK_EQ(risk.stats().rej_rate, 2u);

    config.max_orders_per_win = 0;
    CHECK_EQ(RiskCheck(config).check(order(B, 1), 0), kRejRate);

    config.max_orders_per_win = 16;
    config.rate_window_cycles = 0;
    CHECK_EQ(RiskCheck(config).check(order(B, 1), 0), kRejRate);  // Fail closed when rate_en && window == 0.
    config.rate_window_cycles = 100;

    RiskCheck full(config);
    for (int i = 0; i < 16; ++i) CHECK_EQ(full.check(order(B, 1), 10), 0);
    CHECK_EQ(full.check(order(B, 1), 10), kRejRate);
}

TEST(risk, kill_switch_latches) {
    RiskCheck risk(relaxed());
    risk.set_kill_switch(true);
    CHECK_EQ(risk.check(order(B, 1), 0), kRejKill);
    risk.clear_kill();  // Ignored while the switch is on.
    CHECK(risk.kill_latched());
    risk.set_kill_switch(false);
    CHECK_EQ(risk.check(order(B, 1), 0), kRejKill);
    risk.clear_kill();
    CHECK_EQ(risk.check(order(B, 1), 0), 0);
}

TEST(risk, all_reasons_are_reported_together) {
    RiskCheck::Config config;
    config.max_order_qty = 10;
    config.max_pos = 10;
    config.max_orders_per_win = 0;
    RiskCheck risk(config);
    risk.set_kill_switch(true);
    CHECK_EQ(risk.check(order(S, 11, 0), 0), 0b11111);
    CHECK_EQ(risk.stats().reject, 1u);
    CHECK_EQ(risk.stats().rej_kill + risk.stats().rej_size + risk.stats().rej_pos + risk.stats().rej_price +
                 risk.stats().rej_rate,
             5u);
    CHECK_EQ(risk.stats().pass, 0u);
    CHECK_EQ(risk.position(0), 0);
}

TEST(risk, hw_exact_pos_clamp_wrap_and_fifo_ring) {
    // 1. max_pos clamps to INT32_MAX (0x7FFF_FFFF) matching tf_risk_check.
    auto cfg = relaxed();
    cfg.hw_exact = true;
    cfg.max_pos = 0x8000'0000u;
    RiskCheck pos_risk(cfg);
    std::uint32_t rem = 0x7FFF'FFFFu;
    while (rem > 0) {
        const std::uint32_t qty = rem < 999'999u ? rem : 999'999u;
        CHECK_EQ(pos_risk.check(order(B, qty), 0), 0);
        rem -= qty;
    }
    CHECK_EQ(pos_risk.position(0), static_cast<std::int64_t>(0x7FFF'FFFFu));
    CHECK_EQ(pos_risk.check(order(B, 1), 0), kRejPos);

    // 2. 32-bit cycle wraparound inside the rate window.
    auto rate_cfg = relaxed();
    rate_cfg.hw_exact = true;
    rate_cfg.rate_en = true;
    rate_cfg.max_orders_per_win = 1;
    rate_cfg.rate_window_cycles = 100;
    RiskCheck wrap(rate_cfg);
    CHECK_EQ(wrap.check(order(B, 1), 0xFFFF'FFF0), 0);
    CHECK_EQ(wrap.check(order(B, 1), 0x0000'0053), kRejRate);  // delta = 99
    CHECK_EQ(wrap.check(order(B, 1), 0x0000'0054), 0);         // delta = 100

    // 3. Clearing rate ring when window=0, even while rate_en=false.
    rate_cfg.rate_en = false;
    RiskCheck ring(rate_cfg);
    CHECK_EQ(ring.check(order(B, 1), 0), 0);
    CHECK_EQ(ring.check(order(B, 1), 1), 0);
    CHECK_EQ(ring.rate_ring_count(), 2u);
    ring.set_rate_config(false, 1, 0);
    CHECK_EQ(ring.rate_ring_count(), 0u);
    ring.set_rate_config(true, 1, 100);
    CHECK_EQ(ring.check(order(B, 1), 2), 0);  // Old entries were cleared when window hit 0.

    // 4. Overwrite-oldest ring when full even while rate_en=false.
    ring.set_rate_config(false, 16, 1000);
    for (std::uint64_t c = 10; c < 30; ++c) {
        CHECK_EQ(ring.check(order(B, 1), c), 0);
    }
    CHECK_EQ(ring.rate_ring_count(), RiskCheck::kRateSlots);

    // 5. FIFO-head pops at most 1 entry per cycle when multiple entries share the same expiry edge.
    auto burst_cfg = relaxed();
    burst_cfg.hw_exact = true;
    burst_cfg.rate_en = true;
    burst_cfg.max_orders_per_win = 16;
    burst_cfg.rate_window_cycles = 100;
    RiskCheck burst(burst_cfg);
    for (int i = 0; i < 16; ++i) CHECK_EQ(burst.check(order(B, 1), 0), 0);
    CHECK_EQ(burst.check(order(B, 1), 99), kRejRate);
    CHECK_EQ(burst.check(order(B, 1), 100), 0);  // 1 pops -> 15 -> push 100 -> 16
    CHECK_EQ(burst.check(order(B, 1), 101), 0);  // 1 pops -> 15 -> push 101 -> 16
    CHECK_EQ(burst.check(order(B, 1), 116), 0);

    // 6. Idle gap > 2^32 cycles clears expired entries (no 32-bit wrap false reject).
    auto gap_cfg = relaxed();
    gap_cfg.hw_exact = true;
    gap_cfg.rate_en = true;
    gap_cfg.max_orders_per_win = 1;
    gap_cfg.rate_window_cycles = 1000;
    RiskCheck idle(gap_cfg);
    CHECK_EQ(idle.check(order(B, 1), 0), 0);
    CHECK_EQ(idle.check(order(B, 1), (1ULL << 32) + 500), 0);
    CHECK_EQ(idle.check(order(B, 1), (2ULL << 32) + 1499), 0);

    // 7. Nonzero rate_window_cycles mutations with explicit cycle match tf_risk_check.
    {
        // Grow 10 -> 1000 after entry at 0 already expired at 10.
        auto c = relaxed();
        c.hw_exact = true;
        c.rate_en = true;
        c.max_orders_per_win = 1;
        c.rate_window_cycles = 10;
        RiskCheck r(c);
        CHECK_EQ(r.check(order(B, 1), 0), 0);
        r.set_rate_config(true, 1, 1000, 50);
        CHECK_EQ(r.check(order(B, 1), 50), 0);
    }
    {
        // Shrink 1000 -> 10 with 2 entries [0, 1]; at cycle 102 only 1 pops per cycle -> eff=1 blocks max=1.
        auto c = relaxed();
        c.hw_exact = true;
        c.rate_en = true;
        c.max_orders_per_win = 2;
        c.rate_window_cycles = 1000;
        RiskCheck r(c);
        CHECK_EQ(r.check(order(B, 1), 0), 0);
        CHECK_EQ(r.check(order(B, 1), 1), 0);
        r.set_rate_config(true, 1, 10, 102);
        CHECK_EQ(r.check(order(B, 1), 102), kRejRate);
        CHECK_EQ(r.check(order(B, 1), 103), 0);
    }
}
