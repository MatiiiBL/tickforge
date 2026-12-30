// Order book. Mirrors tf_order_book (docs/architecture.md 4.7).
//
// Two storage modes share one command policy:
//   bounded = false  exact golden book (unordered_map + map, no capacity limits)
//   bounded = true   hardware-exact book: set-associative order table and depth-limited levels
#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <unordered_map>
#include <vector>

#include "tickforge/types.hpp"

namespace tickforge {

class OrderBook {
public:
    struct Config {
        bool bounded = false;
        std::uint32_t order_sets = 2048;  // Power of two
        std::uint32_t order_ways = 4;
        std::uint32_t level_depth = 64;  // LEVEL_BANKS * LEVEL_ROWS
    };

    struct Stats {
        std::uint64_t cmd = 0;
        std::uint64_t live_orders = 0;
        std::uint64_t peak_orders = 0;
        std::uint64_t collision = 0;  // Inserts into a set that already held another order
        std::uint64_t table_full = 0;
        std::uint64_t dup_ref = 0;
        std::uint64_t order_miss = 0;
        std::uint64_t over_exec = 0;
        std::uint64_t zero_qty = 0;
        std::uint64_t sym_mismatch = 0;
        std::uint64_t level_overflow = 0;
        std::uint64_t level_evict = 0;
        std::uint64_t level_miss = 0;
        std::uint64_t qty_overflow = 0;
        std::uint64_t last_full_ref = 0;
        bool book_degraded = false;
        bool flag_table_full = false;
        bool flag_dup_ref = false;
        bool flag_order_miss = false;
        bool flag_over_exec = false;
        bool flag_sym_mismatch = false;
        bool flag_level_overflow = false;

        template <class F>
        void visit(F&& f) const {
            f("stat_cmd_cnt", cmd);
            f("stat_live_orders", live_orders);
            f("stat_peak_orders", peak_orders);
            f("stat_collision_cnt", collision);
            f("stat_table_full_cnt", table_full);
            f("stat_dup_ref_cnt", dup_ref);
            f("stat_order_miss_cnt", order_miss);
            f("stat_over_exec_cnt", over_exec);
            f("stat_zero_qty_cnt", zero_qty);
            f("stat_sym_mismatch_cnt", sym_mismatch);
            f("stat_level_overflow_cnt", level_overflow);
            f("stat_level_evict_cnt", level_evict);
            f("stat_level_miss_cnt", level_miss);
            f("stat_qty_overflow_cnt", qty_overflow);
            f("last_full_ref", last_full_ref);
            f("book_degraded", std::uint64_t{book_degraded});
            f("flag_table_full", std::uint64_t{flag_table_full});
            f("flag_dup_ref", std::uint64_t{flag_dup_ref});
            f("flag_order_miss", std::uint64_t{flag_order_miss});
            f("flag_over_exec", std::uint64_t{flag_over_exec});
            f("flag_sym_mismatch", std::uint64_t{flag_sym_mismatch});
            f("flag_level_overflow", std::uint64_t{flag_level_overflow});
        }
    };

    // Throws std::invalid_argument for an unusable bounded geometry.
    explicit OrderBook(const Config& config);

    // Applies one command and returns the single update the RTL emits for it.
    BookUpdate process(const BookCmd& cmd);

    const Config& config() const { return config_; }
    const Stats& stats() const { return stats_; }
    const Top5& top(std::size_t sym_idx) const { return top_[sym_idx]; }
    std::size_t level_count(std::size_t sym_idx, Side side) const;
    std::size_t max_level_count(std::size_t sym_idx, Side side) const {
        return max_levels_[sym_idx][static_cast<std::size_t>(side)];
    }

private:
    struct Order {
        std::uint8_t sym_idx = 0;
        Side side = Side::Buy;
        bool in_levels = false;  // tf_ord_entry_t.in_levels
        std::uint32_t price = 0;
        std::uint32_t shares = 0;
    };
    struct Slot {
        bool valid = false;
        std::uint64_t ref = 0;
        Order order;
    };
    struct Level {
        std::uint32_t price = 0;
        std::uint64_t shares = 0;  // Exact in golden mode; saturates at 32 bits in bounded mode.
        std::uint32_t order_cnt = 0;
    };
    using GoldenLevels = std::map<std::uint32_t, Level>;  // Keyed by rank_key(), best first
    using BoundedLevels = std::vector<Level>;             // Sorted best first

    void add_order(std::uint64_t ref, std::uint8_t sym_idx, Side side, std::uint32_t price, std::uint32_t shares);
    void reduce_order(std::uint64_t ref, Order& order, std::uint32_t shares);
    void remove_order(std::uint64_t ref, const Order& order);

    // Looks up cmd.order_ref, counting a miss or a symbol mismatch.
    Order* find_checked(const BookCmd& cmd);
    Order* find_order(std::uint64_t ref);
    bool insert_order(std::uint64_t ref, const Order& order);  // False when the set is full
    void erase_order(std::uint64_t ref);
    std::span<Slot> bucket(std::uint64_t ref);

    // Returns whether the price is tracked in the level table afterwards.
    bool level_add(std::uint8_t sym_idx, Side side, std::uint32_t price, std::uint32_t shares);
    void level_reduce(const Order& order, std::uint32_t shares, bool order_removed);
    Top5 snapshot(std::size_t sym_idx) const;

    Config config_;
    Stats stats_;
    std::unordered_map<std::uint64_t, Order> golden_orders_;
    std::array<std::array<GoldenLevels, 2>, kNumSymbols> golden_levels_;
    std::vector<Slot> slots_;
    std::array<std::array<BoundedLevels, 2>, kNumSymbols> bounded_levels_;
    std::array<Top5, kNumSymbols> top_{};
    std::array<std::array<std::size_t, 2>, kNumSymbols> max_levels_{};
};

}  // namespace tickforge
