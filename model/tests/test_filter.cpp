#include "test_util.hpp"
#include "tickforge/itch_decoder.hpp"
#include "tickforge/symbol_filter.hpp"

using namespace tickforge;
using namespace test;

namespace {

SymbolFilter::Config two_symbols() {
    SymbolFilter::Config config;
    config.slots[0] = {true, pack_symbol("AAPL"), std::nullopt};
    config.slots[1] = {true, pack_symbol("MSFT"), std::nullopt};
    return config;
}

std::optional<BookCmd> send(SymbolFilter& filter, const ByteVec& raw) {
    ItchDecoder decoder;
    return filter.process(*decoder.decode(raw, 1));
}

}  // namespace

TEST(filter, directory_binds_locate) {
    SymbolFilter filter(two_symbols());
    CHECK(!send(filter, itch_add(1, 'B', 1, 1, "MSFT    ", 77)));  // Not bound yet.
    CHECK_EQ(filter.stats().filtered, 1u);
    CHECK(!send(filter, itch_dir("MSFT    ", 77)));
    CHECK(!send(filter, itch_dir("TSLA    ", 78)));
    CHECK_EQ(filter.stats().dir_bind, 1u);
    CHECK_EQ(filter.stats().locate_valid, 0b10);
    const auto cmd = send(filter, itch_add(1, 'S', 5, 6, "MSFT    ", 77));
    CHECK(cmd && cmd->op == BookOp::Add && cmd->sym_idx == 1 && cmd->side == Side::Sell);
    CHECK(cmd && cmd->stock_symbol == pack_symbol("MSFT") && cmd->shares == 5 && cmd->price == 6);
    CHECK(!send(filter, itch_add(2, 'B', 1, 1, "TSLA    ", 78)));
}

TEST(filter, directory_rebinds_locate) {
    SymbolFilter filter(two_symbols());
    send(filter, itch_dir("AAPL    ", 5));
    send(filter, itch_dir("AAPL    ", 6));
    CHECK(!send(filter, itch_add(1, 'B', 1, 1, "AAPL    ", 5)));
    CHECK(send(filter, itch_add(1, 'B', 1, 1, "AAPL    ", 6)).has_value());
}

TEST(filter, locate_zero_and_max_do_not_alias) {
    SymbolFilter filter(two_symbols());
    CHECK(!send(filter, itch_add(1, 'B', 1, 1, "AAPL    ", 0)));  // Unbound slots hold locate 0 internally.
    send(filter, itch_dir("AAPL    ", 65'535));
    CHECK(send(filter, itch_add(1, 'B', 1, 1, "AAPL    ", 65'535)).has_value());
    CHECK(!send(filter, itch_add(1, 'B', 1, 1, "AAPL    ", 255)));
}

TEST(filter, static_locate) {
    auto config = two_symbols();
    config.slots[1].static_locate = 300;
    SymbolFilter filter(config);
    const auto cmd = send(filter, itch_add(1, 'B', 1, 1, "MSFT    ", 300));
    CHECK(cmd && cmd->sym_idx == 1);
}

TEST(filter, trading_state) {
    SymbolFilter filter(two_symbols());
    send(filter, itch_dir("AAPL    ", 1));
    CHECK(!send(filter, itch_add(1, 'B', 1, 1))->sym_halted);
    for (const char state : {'H', 'P', 'Q'}) {
        CHECK(!send(filter, itch_action("AAPL    ", 1, state)));
        CHECK(send(filter, itch_add(1, 'B', 1, 1))->sym_halted);
        CHECK_EQ(filter.stats().halted, 0b01);
        const auto sys_cmd = send(filter, itch('S', 0));
        CHECK(sys_cmd && !sys_cmd->sym_halted && sys_cmd->stock_symbol == 0);
        send(filter, itch_action("AAPL    ", 1, 'T'));
        CHECK(!send(filter, itch_add(1, 'B', 1, 1))->sym_halted);
    }

    auto config = two_symbols();
    config.assume_trading_default = false;
    CHECK_EQ(SymbolFilter(config).stats().halted, 0xFF);
}

TEST(filter, op_mapping_and_system_events) {
    SymbolFilter filter(two_symbols());
    send(filter, itch_dir("AAPL    ", 1));
    ByteVec exec_px = itch('C');
    exec_px[31] = 'Y';
    CHECK(send(filter, itch('E'))->op == BookOp::Exec);
    CHECK(send(filter, exec_px)->op == BookOp::Exec);
    CHECK_EQ(send(filter, exec_px)->msg_type, 'C');
    CHECK(send(filter, itch('X'))->op == BookOp::Cancel);
    CHECK(send(filter, itch('D'))->op == BookOp::Delete);
    CHECK(send(filter, itch('U'))->op == BookOp::Replace);
    ByteVec sys = itch('S', 0);
    sys[11] = 'C';
    const auto cmd = send(filter, sys);
    CHECK(cmd && cmd->op == BookOp::Sys && cmd->event_code == 'C');
    CHECK_EQ(filter.stats().last_sys_event, 'C');
    CHECK_EQ(filter.stats().pass, 7u);
    for (const char type : {'P', 'Q', 'B', 'I', 'N', 'O', 'Y', 'L', 'V', 'W', 'K', 'J', 'h'}) {
        CHECK(!send(filter, itch(type)));
    }
    CHECK_EQ(filter.stats().filtered, 13u);
}
