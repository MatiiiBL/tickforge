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
    struct Config {
        SymbolFilter::Config filter;
        OrderBook::Config book;
        Strategy::Config strategy;
        RiskCheck::Config risk;
        char time_in_force = '0';
        bool kill_switch = false;  // Level of the external kill input at reset
        // The model has no clock: cycle = ITCH timestamp / clock_period_ns. It drives only the
        // strategy cooldown and the risk rate window.
        std::uint32_t clock_period_ns = 8;
    };

    // Everything produced by one message that reached the book.
    struct Event {
        std::uint64_t timestamp_ns = 0;
        BookCmd cmd;
        BookUpdate update;
        std::optional<OrderReq> order;
        std::uint8_t reject_reason = 0;
        std::optional<OuchBytes> ouch;
    };

    explicit Engine(const Config& config);

    // Returns nullopt when the decoder rejects the message or the filter consumes it.
    std::optional<Event> on_message(Bytes raw, std::uint64_t seq);

    ItchDecoder decoder;
    SymbolFilter filter;
    OrderBook book;
    Strategy strategy;
    RiskCheck risk;
    OuchEncoder ouch;

private:
    std::uint32_t clock_period_ns_;
};

}  // namespace tickforge
