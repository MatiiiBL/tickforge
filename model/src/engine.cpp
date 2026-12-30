#include "tickforge/engine.hpp"

#include <stdexcept>

namespace tickforge {

Engine::Engine(const Config& config)
    : filter(config.filter),
      book(config.book),
      strategy(config.strategy),
      risk(config.risk),
      ouch(config.time_in_force),
      clock_period_ns_(config.clock_period_ns) {
    if (clock_period_ns_ == 0) {
        throw std::invalid_argument("clock_period_ns must be nonzero");
    }
    risk.set_kill_switch(config.kill_switch);
}

std::optional<Engine::Event> Engine::on_message(Bytes raw, std::uint64_t seq) {
    const auto msg = decoder.decode(raw, seq);
    if (!msg) {
        return std::nullopt;
    }
    const auto cmd = filter.process(*msg);
    if (!cmd) {
        return std::nullopt;
    }
    const std::uint64_t cycle = msg->timestamp_ns / clock_period_ns_;
    Event event;
    event.timestamp_ns = msg->timestamp_ns;
    event.cmd = *cmd;
    event.update = book.process(*cmd);
    event.order = strategy.evaluate(event.update, cycle);
    if (event.order) {
        event.reject_reason = risk.check(*event.order, cycle);
        if (event.reject_reason == 0) {
            event.ouch = ouch.encode(*event.order);
        }
    }
    return event;
}

}  // namespace tickforge
