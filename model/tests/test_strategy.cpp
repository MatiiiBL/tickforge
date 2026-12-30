#include "test_util.hpp"
#include "tickforge/strategy_risk_ouch.hpp"

using namespace tickforge;

namespace {

BookUpdate quote(std::uint32_t bid_qty, std::uint32_t ask_qty, std::uint32_t bid = 1000, std::uint32_t ask = 1100) {
    BookUpdate update;
    update.stock_symbol = pack_symbol("AAPL");
    update.seq = 5;
    update.bbo_changed = true;
    update.top.bid[0] = {bid_qty != 0, bid, bid_qty, 1};
    update.top.ask[0] = {ask_qty != 0, ask, ask_qty, 1};
    return update;
}

Strategy::Config enabled() {
    Strategy::Config config;
    config.enabled = true;
    return config;  // Threshold 1/2, minimum depth 100, maximum spread 10000, quantity 100.
}

}  // namespace

TEST(strategy, imbalance_threshold_is_exact) {
    CHECK(Strategy(enabled()).evaluate(quote(300, 100), 0).has_value());   // 200/400 == 1/2
    CHECK(!Strategy(enabled()).evaluate(quote(299, 100), 0).has_value());  // 199/399 < 1/2
    const auto buy = Strategy(enabled()).evaluate(quote(300, 100), 0);
    CHECK(buy && buy->side == Side::Buy && buy->qty == 100 && buy->price == 1100 && buy->seq == 5);
    CHECK(buy && buy->stock_symbol == pack_symbol("AAPL"));
    const auto sell = Strategy(enabled()).evaluate(quote(100, 300), 0);
    CHECK(sell && sell->side == Side::Sell && sell->price == 1000);
}

TEST(strategy, passive_pricing) {
    auto config = enabled();
    config.aggressive = false;
    CHECK_EQ(Strategy(config).evaluate(quote(300, 100), 0)->price, 1000u);
    CHECK_EQ(Strategy(config).evaluate(quote(100, 300), 0)->price, 1100u);
}

TEST(strategy, products_do_not_overflow_32_bits) {
    auto config = enabled();
    config.imb_num = 254;
    config.imb_den = 255;
    CHECK(Strategy(config).evaluate(quote(0xFFFF'FFFF, 1), 0).has_value());
    CHECK(!Strategy(config).evaluate(quote(0xFFFF'FFFF, 0x1000'0000), 0).has_value());
}

TEST(strategy, gating_conditions) {
    const auto fires = [](const Strategy::Config& config, const BookUpdate& update) {
        return Strategy(config).evaluate(update, 0).has_value();
    };
    CHECK(!fires({}, quote(300, 100)));  // Disabled by default.
    CHECK(!fires(enabled(), quote(300, 0)));
    CHECK(!fires(enabled(), quote(0, 300)));
    CHECK(!fires(enabled(), quote(300, 100, 1100, 1100)));  // Locked.
    CHECK(!fires(enabled(), quote(300, 100, 1200, 1100)));  // Crossed.
    CHECK(fires(enabled(), quote(300, 100, 1000, 11'000)));
    CHECK(!fires(enabled(), quote(300, 100, 1000, 11'001)));  // Spread.
    CHECK(fires(enabled(), quote(80, 20)));
    CHECK(!fires(enabled(), quote(79, 20)));  // Depth.
    CHECK(!fires(enabled(), quote(200, 200)));

    BookUpdate update = quote(300, 100);
    update.sym_halted = true;
    CHECK(!fires(enabled(), update));
    update = quote(300, 100);
    update.book_degraded = true;
    CHECK(!fires(enabled(), update));
    auto config = enabled();
    config.halt_on_degraded = false;
    CHECK(fires(config, update));

    update = quote(300, 100);
    update.bbo_changed = false;
    CHECK(!fires(enabled(), update));
    config = enabled();
    config.eval_on_any = true;
    CHECK(fires(config, update));
}

TEST(strategy, edge_trigger) {
    Strategy strategy(enabled());
    CHECK(strategy.evaluate(quote(300, 100), 0).has_value());
    CHECK(!strategy.evaluate(quote(400, 100), 1).has_value());  // Still BUY.
    CHECK(strategy.evaluate(quote(100, 400), 2).has_value());   // Opposite side.
    CHECK(!strategy.evaluate(quote(100, 100), 3).has_value());  // Back to none.
    CHECK(strategy.evaluate(quote(100, 400), 4).has_value());
    CHECK_EQ(strategy.stats().buy_sig, 1u);
    CHECK_EQ(strategy.stats().sell_sig, 2u);
    CHECK_EQ(strategy.stats().eval, 5u);

    BookUpdate other = quote(300, 100);  // Edge state is per symbol.
    other.sym_idx = 1;
    CHECK(strategy.evaluate(other, 5).has_value());

    auto config = enabled();
    config.edge_only = false;
    Strategy level_triggered(config);
    CHECK(level_triggered.evaluate(quote(300, 100), 0).has_value());
    CHECK(level_triggered.evaluate(quote(300, 100), 1).has_value());
}

TEST(strategy, cooldown) {
    auto config = enabled();
    config.edge_only = false;
    config.cooldown_cycles = 10;
    Strategy strategy(config);
    CHECK(strategy.evaluate(quote(300, 100), 3).has_value());  // No cooldown before the first order.
    CHECK(!strategy.evaluate(quote(300, 100), 12).has_value());
    CHECK_EQ(strategy.stats().cooldown_skip, 1u);
    CHECK(strategy.evaluate(quote(300, 100), 13).has_value());

    Strategy wrapping(config);  // cycle_cnt is 32 bits wide in the RTL.
    CHECK(wrapping.evaluate(quote(300, 100), 0xFFFF'FFFE).has_value());
    CHECK(!wrapping.evaluate(quote(300, 100), 0x1'0000'0007).has_value());
    CHECK(wrapping.evaluate(quote(300, 100), 0x1'0000'0008).has_value());
}

TEST(strategy, hw_exact_latches_cooldown_duration) {
    auto config = enabled();
    config.edge_only = false;
    config.cooldown_cycles = 100;
    config.hw_exact = true;
    Strategy strat(config);

    CHECK(strat.evaluate(quote(300, 100), 10).has_value());
    // Lowering cooldown mid-flight does not shorten the already-latched countdown in tf_strategy.
    strat.set_cooldown_cycles(5);
    CHECK(!strat.evaluate(quote(300, 100), 20).has_value());
    CHECK(!strat.evaluate(quote(300, 100), 109).has_value());
    CHECK(strat.evaluate(quote(300, 100), 110).has_value());
    // New fire latches the new duration (5 cycles).
    CHECK(!strat.evaluate(quote(300, 100), 114).has_value());
    CHECK(strat.evaluate(quote(300, 100), 115).has_value());

    // Disabling cooldown bypasses the gate without canceling the countdown if re-enabled.
    strat.set_cooldown_cycles(50);
    CHECK(strat.evaluate(quote(300, 100), 200).has_value());
    strat.set_cooldown_cycles(0);
    CHECK(strat.evaluate(quote(300, 100), 205).has_value());
    strat.set_cooldown_cycles(10);
    CHECK(!strat.evaluate(quote(300, 100), 249).has_value());
    CHECK(strat.evaluate(quote(300, 100), 250).has_value());

    // 32-bit cycle wraparound with hw_exact countdown.
    Strategy wrap(config);
    CHECK(wrap.evaluate(quote(300, 100), 0xFFFF'FFF0).has_value());
    CHECK(!wrap.evaluate(quote(300, 100), 0x0000'0053).has_value());  // delta = 99
    CHECK(wrap.evaluate(quote(300, 100), 0x0000'0054).has_value());   // delta = 100
}
