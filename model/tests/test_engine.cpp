#include "test_util.hpp"
#include "tickforge/engine.hpp"

using namespace tickforge;
using namespace test;

namespace {

Engine::Config config() {
    Engine::Config out;
    out.filter.slots[0] = {true, pack_symbol("AAPL"), std::nullopt};
    out.strategy.enabled = true;
    out.risk.max_pos = 150;
    return out;
}

}  // namespace

TEST(engine, message_to_ouch) {
    Engine engine(config());
    CHECK(!engine.on_message(itch_dir("AAPL    ", 1), 1));
    CHECK(!engine.on_message(itch_add(1, 'S', 100, 1'000'100), 2)->order);
    const auto event = engine.on_message(itch_add(2, 'B', 900, 1'000'000), 3);
    CHECK(event && event->order && event->ouch);
    CHECK_EQ(event->order->price, 1'000'100u);
    CHECK_EQ(event->order->seq, 3u);
    CHECK_EQ(read_be<8>(*event->ouch, 18), 1'000'100u);
    CHECK_EQ(engine.risk.position(0), 100);

    ByteVec del = itch('D');  // Drop the signal, then raise it again: the position limit rejects.
    put_be<8>(del, 11, 2);
    engine.on_message(del, 4);
    const auto rejected = engine.on_message(itch_add(3, 'B', 900, 1'000'000), 5);
    CHECK(rejected && rejected->order && !rejected->ouch);
    CHECK_EQ(rejected->reject_reason, kRejPos);
    CHECK_EQ(engine.ouch.stats().tx_order, 1u);
}

TEST(engine, halted_symbol_does_not_trade) {
    Engine engine(config());
    engine.on_message(itch_dir("AAPL    ", 1), 1);
    engine.on_message(itch_action("AAPL    ", 1, 'H'), 2);
    engine.on_message(itch_add(1, 'S', 100, 1'000'100), 3);
    const auto event = engine.on_message(itch_add(2, 'B', 900, 1'000'000), 4);
    CHECK(event && event->update.sym_halted && !event->order);
}

TEST(engine, cycle_comes_from_the_itch_timestamp) {
    auto cfg = config();
    cfg.strategy.edge_only = false;
    cfg.strategy.cooldown_cycles = 100;
    cfg.risk.max_pos = 10'000;
    Engine engine(cfg);
    engine.on_message(itch_dir("AAPL    ", 1), 1);
    engine.on_message(itch_add(1, 'S', 100, 1'000'100), 2);
    CHECK(engine.on_message(itch_add(2, 'B', 900, 1'000'000, "AAPL    ", 1, 'A', 8'000), 3)->order.has_value());
    CHECK(!engine.on_message(itch_add(3, 'B', 1, 1'000'000, "AAPL    ", 1, 'A', 8'799), 4)->order.has_value());
    CHECK(engine.on_message(itch_add(4, 'B', 1, 1'000'000, "AAPL    ", 1, 'A', 8'800), 5)->order.has_value());
}

TEST(engine, kill_switch_config) {
    auto cfg = config();
    cfg.kill_switch = true;
    Engine engine(cfg);
    engine.on_message(itch_dir("AAPL    ", 1), 1);
    engine.on_message(itch_add(1, 'S', 100, 1'000'100), 2);
    CHECK_EQ(engine.on_message(itch_add(2, 'B', 900, 1'000'000), 3)->reject_reason, kRejKill);
}
