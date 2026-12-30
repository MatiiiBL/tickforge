// Symbol filter and locate CAM. Mirrors tf_symbol_filter (docs/architecture.md 4.6).
#pragma once

#include <array>
#include <cstdint>
#include <optional>

#include "tickforge/types.hpp"

namespace tickforge {

class SymbolFilter {
public:
    struct Slot {
        bool enabled = false;
        std::uint64_t name = 0;                      // pack_symbol()
        std::optional<std::uint16_t> static_locate;  // Pre-loaded at reset; a later 'R' rebinds it.
    };

    struct Config {
        std::array<Slot, kNumSymbols> slots{};
        bool assume_trading_default = true;
    };

    struct Stats {
        std::uint64_t pass = 0;      // Commands forwarded to the book, 'S' included
        std::uint64_t filtered = 0;  // Non-book types and symbols that match no slot
        std::uint64_t dir_bind = 0;
        std::uint8_t locate_valid = 0;
        std::uint8_t halted = 0;
        char last_sys_event = 0;

        template <class F>
        void visit(F&& f) const {
            f("stat_pass_cnt", pass);
            f("stat_filtered_cnt", filtered);
            f("stat_dir_bind_cnt", dir_bind);
            f("sym_locate_valid", std::uint64_t{locate_valid});
            f("sym_halted", std::uint64_t{halted});
            f("last_sys_event", std::uint64_t{static_cast<std::uint8_t>(last_sys_event)});
        }
    };

    explicit SymbolFilter(const Config& config);

    // Returns the book command, or nullopt when the message is consumed here.
    std::optional<BookCmd> process(const ItchMsg& msg);

    const Stats& stats() const { return stats_; }

private:
    std::optional<std::size_t> find_by_name(std::uint64_t name) const;
    std::optional<std::size_t> find_by_locate(std::uint16_t locate) const;
    bool halted(std::size_t slot) const { return (stats_.halted >> slot) & 1; }

    Config config_;
    std::array<std::uint16_t, kNumSymbols> locate_{};
    Stats stats_;
};

}  // namespace tickforge
