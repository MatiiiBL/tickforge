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
