// The full message path: ITCH decode -> filter -> book -> strategy -> risk -> OUCH.
#pragma once

#include <cstdint>
#include <optional>

#include "tickforge/itch_decoder.hpp"
#include "tickforge/order_book.hpp"
#include "tickforge/strategy_risk_ouch.hpp"
#include "tickforge/symbol_filter.hpp"

namespace tickforge {

class Engine {
public:
    enum class TimeMode : std::uint8_t {
        Timestamp = 0,      // cycle = ITCH timestamp_ns / clock_period_ns
        ExplicitCycle = 1,  // cycle supplied by on_message_at()
    };

    struct Config {
        SymbolFilter::Config filter;
        OrderBook::Config book;
        Strategy::Config strategy;
        RiskCheck::Config risk;
        char time_in_force = '0';
        bool kill_switch = false;  // Level of the external kill input at reset
        // Used in TimeMode::Timestamp to derive cycle for strategy cooldown and risk rate window.
        std::uint32_t clock_period_ns = 8;
        TimeMode time_mode = TimeMode::Timestamp;
        bool saturating_counters = false;  // Clamp emitted stat_* counters to UINT32_MAX
        bool hw_exact = false;             // Propagate hw_exact to strategy, risk, and OUCH encoder
    };

    // Everything produced by one message that reached the book.
    struct Event {
        std::uint64_t timestamp_ns = 0;
        std::uint64_t cycle = 0;
        BookCmd cmd;
        BookUpdate update;
        std::optional<OrderReq> order;
        std::uint8_t reject_reason = 0;
        std::optional<OuchBytes> ouch;
    };

    explicit Engine(const Config& config);

    // Timestamp mode entry point. Throws std::logic_error if time_mode == ExplicitCycle.
    // Returns nullopt when the decoder rejects the message or the filter consumes it.
    std::optional<Event> on_message(Bytes raw, std::uint64_t seq);

    // Explicit cycle/event mode entry point: drives cooldown and risk rate checks from `cycle`.
    // Returns nullopt when the decoder rejects the message or the filter consumes it.
    std::optional<Event> on_message_at(Bytes raw, std::uint64_t seq, std::uint64_t cycle);

    // Mirrors tf_moldudp64_parser's 1-entry gap-request register: returns false and increments
    // req_drop_cnt if a request is already pending and req_ready is low.
    bool on_gap_request(bool req_ready);
    void flush_gap_request(bool req_ready);
    bool gap_req_pending() const { return gap_req_pending_; }
    std::uint64_t req_drop_cnt() const { return clamp_counter(req_drop_cnt_); }
    std::uint64_t clamp_counter(std::uint64_t value) const;

    ItchDecoder decoder;
    SymbolFilter filter;
    OrderBook book;
    Strategy strategy;
    RiskCheck risk;
    OuchEncoder ouch;

private:
    std::optional<Event> process_decoded(const ItchMsg& msg, std::uint64_t cycle);

    std::uint32_t clock_period_ns_;
    TimeMode time_mode_;
    bool saturating_counters_;
    bool gap_req_pending_ = false;
    std::uint64_t req_drop_cnt_ = 0;
};

}  // namespace tickforge
