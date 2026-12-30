#include <random>
#include <stdexcept>

#include "test_util.hpp"
#include "tickforge/order_book.hpp"

using namespace tickforge;
using namespace test;

namespace {

BookCmd make(BookOp op, char type, std::uint64_t ref, std::uint32_t shares = 0, std::uint32_t price = 0,
             std::uint8_t sym = 0) {
    BookCmd cmd;
    cmd.op = op;
    cmd.msg_type = type;
    cmd.sym_idx = sym;
    cmd.order_ref = ref;
    cmd.shares = shares;
    cmd.price = price;
    return cmd;
}

BookCmd add(std::uint64_t ref, Side side, std::uint32_t shares, std::uint32_t price, std::uint8_t sym = 0) {
    BookCmd cmd = make(BookOp::Add, 'A', ref, shares, price, sym);
    cmd.side = side;
    return cmd;
}
BookCmd exec(std::uint64_t ref, std::uint32_t shares, std::uint8_t sym = 0) {
    return make(BookOp::Exec, 'E', ref, shares, 0, sym);
}
BookCmd exec_px(std::uint64_t ref, std::uint32_t shares, std::uint32_t price) {
    return make(BookOp::Exec, 'C', ref, shares, price);
}
BookCmd cancel(std::uint64_t ref, std::uint32_t shares) {
    return make(BookOp::Cancel, 'X', ref, shares);
}
BookCmd del(std::uint64_t ref, std::uint8_t sym = 0) {
    return make(BookOp::Delete, 'D', ref, 0, 0, sym);
}
BookCmd replace(std::uint64_t ref, std::uint64_t new_ref, std::uint32_t shares, std::uint32_t price,
                std::uint8_t sym = 0) {
    BookCmd cmd = make(BookOp::Replace, 'U', ref, shares, price, sym);
    cmd.new_order_ref = new_ref;
    return cmd;
}

OrderBook::Config bounded(std::uint32_t sets = 2048, std::uint32_t ways = 4, std::uint32_t depth = 64) {
    return {true, sets, ways, depth};
}

// Runs a policy test against both storage modes.
template <class F>
void both_modes(F&& test) {
    test(OrderBook({}));
    test(OrderBook(bounded()));
}

LevelView level(std::uint32_t price, std::uint32_t qty, std::uint16_t count) {
    return {true, price, qty, count};
}

constexpr LevelView kEmpty{};
constexpr Side B = Side::Buy;
constexpr Side S = Side::Sell;

}  // namespace

TEST(book, add_aggregates_and_sorts_both_sides) {
    both_modes([](OrderBook book) {
        book.process(add(1, B, 100, 1000));
        book.process(add(2, B, 200, 1010));
        book.process(add(3, B, 50, 1000));
        book.process(add(4, S, 10, 1030));
        const auto update = book.process(add(5, S, 20, 1020));
        CHECK(update.top.bid[0] == level(1010, 200, 1));
        CHECK(update.top.bid[1] == level(1000, 150, 2));
        CHECK(update.top.bid[2] == kEmpty);
        CHECK(update.top.ask[0] == level(1020, 20, 1));
        CHECK(update.top.ask[1] == level(1030, 10, 1));
        CHECK_EQ(book.stats().live_orders, 5u);
    });
}

TEST(book, change_flags) {
    both_modes([](OrderBook book) {
        auto update = book.process(add(1, B, 100, 1000));
        CHECK(update.bbo_changed && update.top5_changed);
        update = book.process(add(2, B, 100, 990));
        CHECK(!update.bbo_changed && update.top5_changed);
        for (std::uint32_t i = 0; i < 3; ++i) book.process(add(3 + i, B, 100, 980 - 10 * i));
        update = book.process(add(6, B, 100, 900));  // Rank 5: outside the top 5.
        CHECK(!update.bbo_changed && !update.top5_changed);
        update = book.process(exec(1, 40));
        CHECK(update.bbo_changed && update.top5_changed);
        update = book.process(replace(2, 7, 100, 990));  // Same price and size: no visible change.
        CHECK(!update.bbo_changed && !update.top5_changed);
        update = book.process(make(BookOp::Sys, 'S', 0));
        CHECK(!update.bbo_changed && !update.top5_changed);
        CHECK(update.top.bid[0] == level(1000, 60, 1));
    });
}

TEST(book, execute_cancel_delete_lifecycle) {
    both_modes([](OrderBook book) {
        book.process(add(1, B, 100, 1000));
        CHECK(book.process(exec(1, 30)).top.bid[0] == level(1000, 70, 1));
        CHECK(book.process(cancel(1, 20)).top.bid[0] == level(1000, 50, 1));
        CHECK(book.process(exec(1, 50)).top.bid[0] == kEmpty);
        CHECK_EQ(book.stats().live_orders, 0u);
        book.process(add(2, S, 10, 2000));
        book.process(add(3, S, 15, 2000));
        CHECK(book.process(del(2)).top.ask[0] == level(2000, 15, 1));
        CHECK(book.process(cancel(3, 15)).top.ask[0] == kEmpty);
        CHECK_EQ(book.stats().peak_orders, 2u);
        CHECK_EQ(book.stats().over_exec, 0u);
        CHECK_EQ(book.stats().order_miss, 0u);
    });
}

TEST(book, exec_with_price_uses_resting_price) {
    both_modes([](OrderBook book) {
        book.process(add(1, B, 100, 1000));
        book.process(add(2, B, 100, 990));
        const auto update = book.process(exec_px(1, 60, 990));  // Printed at 990, resting at 1000.
        CHECK(update.top.bid[0] == level(1000, 40, 1));
        CHECK(update.top.bid[1] == level(990, 100, 1));
    });
}

TEST(book, replace_inherits_side_and_symbol) {
    both_modes([](OrderBook book) {
        book.process(add(1, S, 100, 1000, 3));
        const auto update = book.process(replace(1, 2, 70, 1005, 3));
        CHECK_EQ(update.sym_idx, 3);
        CHECK(update.top.ask[0] == level(1005, 70, 1));
        CHECK(update.top.bid[0] == kEmpty);
        book.process(exec(1, 1, 3));
        CHECK_EQ(book.stats().order_miss, 1u);  // The old reference is gone.
        CHECK(book.process(exec(2, 70, 3)).top.ask[0] == kEmpty);
    });
}

TEST(book, replace_special_cases) {
    both_modes([](OrderBook book) {
        book.process(add(1, B, 100, 1000));
        book.process(replace(9, 10, 100, 1000));  // Unknown original: no phantom order.
        CHECK_EQ(book.stats().order_miss, 1u);
        CHECK_EQ(book.stats().live_orders, 1u);

        CHECK(book.process(replace(1, 1, 40, 995)).top.bid[0] == level(995, 40, 1));  // Reference reused.
        CHECK_EQ(book.stats().dup_ref, 0u);

        book.process(add(2, B, 5, 990));
        CHECK(book.process(replace(1, 2, 50, 1000)).top.bid[0] == level(990, 5, 1));  // New ref taken.
        CHECK_EQ(book.stats().dup_ref, 1u);

        CHECK(book.process(replace(2, 3, 0, 1000)).top.bid[0] == kEmpty);  // Zero shares kills it.
        CHECK_EQ(book.stats().live_orders, 0u);
        CHECK_EQ(book.stats().zero_qty, 0u);
    });
}

TEST(book, over_execute_clamps_to_the_order) {
    both_modes([](OrderBook book) {
        book.process(add(1, B, 100, 1000));
        book.process(add(2, B, 30, 1000));
        CHECK(book.process(exec(1, 101)).top.bid[0] == level(1000, 30, 1));
        CHECK(book.process(cancel(2, 0xFFFF'FFFF)).top.bid[0] == kEmpty);
        CHECK_EQ(book.stats().over_exec, 2u);
        CHECK(book.stats().flag_over_exec);
        CHECK(!book.stats().book_degraded);
    });
}

TEST(book, rejects_zero_duplicate_missing_and_foreign_orders) {
    both_modes([](OrderBook book) {
        CHECK(!book.process(add(1, B, 0, 1000)).top5_changed);
        CHECK_EQ(book.stats().zero_qty, 1u);
        book.process(add(1, B, 100, 1000));
        CHECK(!book.process(add(1, S, 50, 1010)).top5_changed);
        CHECK_EQ(book.stats().dup_ref, 1u);

        for (const auto& cmd : {exec(7, 1), exec_px(7, 1, 1), cancel(7, 1), del(7), replace(7, 8, 1, 1)}) {
            CHECK(!book.process(cmd).top5_changed);
        }
        CHECK_EQ(book.stats().order_miss, 5u);

        for (const auto& cmd : {exec(1, 1, 2), del(1, 2), replace(1, 8, 1, 1, 2)}) book.process(cmd);
        CHECK_EQ(book.stats().sym_mismatch, 3u);
        CHECK(book.top(0).bid[0] == level(1000, 100, 1));
        CHECK(book.top(2) == Top5{});
        CHECK_EQ(book.stats().live_orders, 1u);
        CHECK(book.stats().flag_dup_ref && book.stats().flag_order_miss && book.stats().flag_sym_mismatch);
        CHECK(!book.stats().book_degraded);
    });
}

TEST(book, deletion_promotes_rank_5_into_the_top_5) {
    both_modes([](OrderBook book) {
        for (std::uint32_t i = 0; i < 7; ++i) {
            book.process(add(1 + i, B, 100 + i, 1000 - 10 * i));
            book.process(add(11 + i, S, 200 + i, 1100 + 10 * i));
        }
        CHECK(book.top(0).bid[4] == level(960, 104, 1));
        auto update = book.process(del(3));  // Rank 2 leaves: 950 moves from rank 5 to rank 4.
        CHECK(!update.bbo_changed && update.top5_changed);
        CHECK(update.top.bid[2] == level(970, 103, 1));
        CHECK(update.top.bid[4] == level(950, 105, 1));
        update = book.process(exec(11, 200));  // Best ask fully executed.
        CHECK(update.bbo_changed);
        CHECK(update.top.ask[0] == level(1110, 201, 1));
        CHECK(update.top.ask[4] == level(1150, 205, 1));
    });
}

TEST(book, extreme_prices) {
    both_modes([](OrderBook book) {
        book.process(add(1, B, 1, 0));
        book.process(add(2, B, 1, 0xFFFF'FFFF));
        book.process(add(3, S, 1, 0));
        book.process(add(4, S, 1, 0xFFFF'FFFF));
        CHECK_EQ(book.top(0).bid[0].price, 0xFFFF'FFFFu);
        CHECK_EQ(book.top(0).bid[1].price, 0u);
        CHECK_EQ(book.top(0).ask[0].price, 0u);
        CHECK_EQ(book.top(0).ask[1].price, 0xFFFF'FFFFu);
    });
}

TEST(book, symbols_are_independent) {
    both_modes([](OrderBook book) {
        for (std::uint8_t sym = 0; sym < 8; ++sym) book.process(add(100 + sym, B, 10u + sym, 1000, sym));
        for (std::uint8_t sym = 0; sym < 8; ++sym) CHECK(book.top(sym).bid[0] == level(1000, 10u + sym, 1));
    });
}

TEST(book, quantity_overflow_saturates) {
    both_modes([](OrderBook book) {
        book.process(add(1, B, 0xFFFF'FFFF, 1000));
        const auto update = book.process(add(2, B, 1, 1000));
        CHECK(update.top.bid[0] == level(1000, 0xFFFF'FFFF, 2));
        CHECK_EQ(book.stats().qty_overflow, 1u);
    });
    // The bounded level loses the excess but never underflows.
    OrderBook book(bounded());
    book.process(add(1, B, 0xFFFF'FFFF, 1000));
    book.process(add(2, B, 100, 1000));
    CHECK(book.process(del(1)).top.bid[0] == level(1000, 0, 1));
    CHECK(book.process(del(2)).top.bid[0] == kEmpty);
}

TEST(book, colliding_orders_coexist_until_the_set_is_full) {
    OrderBook book(bounded(16, 4));
    const auto ref = [](std::uint64_t i) { return 5 + 16 * i; };  // Small refs hash to ref % 16.
    for (std::uint64_t i = 0; i < 4; ++i) book.process(add(ref(i), B, 10, 1000));
    CHECK_EQ(book.stats().collision, 3u);
    CHECK(!book.stats().book_degraded);

    auto update = book.process(add(ref(4), B, 10, 1000));
    CHECK(update.book_degraded);
    CHECK(update.top.bid[0] == level(1000, 40, 4));  // Rejected shares never reach the level.
    CHECK_EQ(book.stats().table_full, 1u);
    CHECK_EQ(book.stats().last_full_ref, ref(4));
    CHECK(book.stats().flag_table_full);
    CHECK_EQ(book.stats().live_orders, 4u);

    book.process(del(ref(1)));  // The freed way is reused.
    update = book.process(add(ref(5), B, 7, 1000));
    CHECK(update.top.bid[0] == level(1000, 37, 4));
    CHECK(update.book_degraded);  // Sticky.
    CHECK(book.process(exec(ref(5), 7)).top.bid[0] == level(1000, 30, 3));
}

TEST(book, replace_into_a_full_set) {
    OrderBook book(bounded(16, 2));
    book.process(add(1, B, 10, 1000));
    book.process(add(17, B, 10, 1000));
    book.process(add(2, B, 10, 1010));
    auto update = book.process(replace(2, 33, 5, 1010));  // Original removed, replacement rejected.
    CHECK(update.top.bid[0] == level(1000, 20, 2));
    CHECK_EQ(book.stats().table_full, 1u);
    CHECK_EQ(book.stats().last_full_ref, 33u);
    update = book.process(replace(1, 33, 5, 1010));  // Same set: the original's way is free again.
    CHECK(update.top.bid[0] == level(1010, 5, 1));
    CHECK_EQ(book.stats().table_full, 1u);
}

TEST(book, level_overflow_keeps_better_levels) {
    OrderBook book(bounded(2048, 4, 6));
    for (std::uint32_t i = 0; i < 6; ++i) book.process(add(1 + i, S, 10, 1000 + 10 * i));
    book.process(add(7, S, 10, 1060));  // Worse than every tracked level.
    CHECK_EQ(book.stats().level_overflow, 1u);
    CHECK_EQ(book.stats().level_evict, 0u);
    CHECK(book.stats().flag_level_overflow);
    CHECK(!book.stats().book_degraded);
    CHECK_EQ(book.level_count(0, S), 6u);
    CHECK_EQ(book.stats().live_orders, 7u);

    book.process(exec(7, 4));  // Untracked order: no level change and no spurious miss.
    book.process(del(7));
    CHECK_EQ(book.stats().level_miss, 0u);
    CHECK_EQ(book.stats().live_orders, 6u);
    book.process(add(8, S, 5, 1050));  // The last tracked level still aggregates.
    CHECK_EQ(book.stats().level_overflow, 1u);
}

TEST(book, level_eviction_and_later_miss) {
    OrderBook book(bounded(2048, 4, 6));
    for (std::uint32_t i = 0; i < 6; ++i) book.process(add(1 + i, B, 10, 1000 - 10 * i));
    const auto update = book.process(add(7, B, 10, 1005));  // Evicts 950.
    CHECK(update.top.bid[0] == level(1005, 10, 1));
    CHECK(update.top.bid[4] == level(970, 10, 1));
    CHECK(update.book_degraded);
    CHECK_EQ(book.stats().level_evict, 1u);
    CHECK_EQ(book.stats().level_overflow, 0u);
    CHECK_EQ(book.level_count(0, B), 6u);
    CHECK(!book.process(del(6)).top5_changed);  // Order 6 rested at the evicted price.
    CHECK_EQ(book.stats().level_miss, 1u);
    CHECK_EQ(book.stats().live_orders, 6u);
    CHECK_EQ(book.level_count(0, B), 6u);
}

TEST(book, stale_order_on_a_recreated_level_never_underflows) {
    OrderBook book(bounded(2048, 4, 2));
    book.process(add(1, B, 500, 900));
    book.process(add(2, B, 10, 1000));
    book.process(add(3, B, 10, 1010));  // Evicts 900 while order 1 rests there.
    book.process(del(2));
    book.process(add(4, B, 100, 900));  // Re-creates 900 with only order 4.
    book.process(add(5, B, 100, 900));
    CHECK(book.process(del(1)).top.bid[1] == level(900, 0, 1));  // Clamped at zero.
    book.process(del(4));
    CHECK_EQ(book.level_count(0, B), 1u);
    book.process(del(5));
    CHECK_EQ(book.stats().level_miss, 1u);
}

TEST(book, rejects_unusable_geometry) {
    for (const auto& config : {bounded(0), bounded(1000), bounded(16, 0), bounded(16, 4, 0)}) {
        bool threw = false;
        try {
            OrderBook book(config);
        } catch (const std::invalid_argument&) {
            threw = true;
        }
        CHECK(threw);
    }
}

// Random valid and invalid traffic must give identical updates in both modes while nothing overflows.
TEST(book, bounded_matches_golden_without_overflow) {
    constexpr std::uint64_t kWindow = 400;  // Every order is deleted once it is this many refs old.
    OrderBook golden({});
    // 400 consecutive refs over 128 sets: collisions are constant but no set needs more than 4 ways.
    OrderBook hardware(bounded(128, 4, 64));
    std::mt19937_64 rng(1);
    const auto pick = [&](std::uint64_t bound) { return rng() % bound; };
    std::vector<std::uint8_t> sym_of{0};  // Symbol of each reference; index = reference.
    std::uint64_t top5_changes = 0;
    bool diverged = false;
    const auto apply = [&](const BookCmd& cmd) {
        const BookUpdate expected = golden.process(cmd);
        const BookUpdate actual = hardware.process(cmd);
        diverged = !(actual.top == expected.top) || actual.bbo_changed != expected.bbo_changed ||
                   actual.top5_changed != expected.top5_changed;
        top5_changes += expected.top5_changed ? 1 : 0;
    };

    for (int i = 0; i < 200'000 && !diverged; ++i) {
        const std::uint64_t next_ref = sym_of.size();
        const std::uint64_t oldest = next_ref > kWindow ? next_ref - kWindow : 0;
        const std::uint64_t ref = oldest + pick(next_ref - oldest);
        const std::uint8_t sym = pick(20) == 0 ? static_cast<std::uint8_t>(pick(8)) : sym_of[ref];
        const auto shares = static_cast<std::uint32_t>(pick(12) * 25);
        const auto price = static_cast<std::uint32_t>(1'000'000 + 100 * pick(40));
        const std::uint64_t action = pick(8);
        if (action < 3) {
            const auto new_sym = static_cast<std::uint8_t>(pick(8));
            sym_of.push_back(new_sym);
            apply(add(next_ref, pick(2) ? S : B, shares, price, new_sym));
        } else if (action < 5) {
            apply(exec(ref, shares, sym));
        } else if (action < 6) {
            sym_of.push_back(sym_of[ref]);
            apply(replace(ref, next_ref, shares, price, sym));
        } else {
            apply(del(ref, sym));
        }
        if (sym_of.size() > next_ref && !diverged) {
            apply(del(oldest, sym_of[oldest]));
        }
    }
    CHECK(!diverged);

    const auto& hw = hardware.stats();
    CHECK_EQ(hw.table_full + hw.level_overflow + hw.level_evict + hw.level_miss, 0u);
    CHECK_EQ(hw.live_orders, golden.stats().live_orders);
    CHECK_EQ(hw.peak_orders, golden.stats().peak_orders);
    CHECK_EQ(hw.order_miss, golden.stats().order_miss);
    CHECK_EQ(hw.over_exec, golden.stats().over_exec);
    CHECK_EQ(hw.sym_mismatch, golden.stats().sym_mismatch);
    // The run must have exercised these paths for the comparison to mean anything.
    CHECK(hw.collision > 1000 && hw.order_miss > 1000 && hw.over_exec > 1000 && hw.sym_mismatch > 100);
    CHECK(top5_changes > 50'000);
}
