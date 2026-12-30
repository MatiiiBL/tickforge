#include "tickforge/engine.hpp"

#include <stdexcept>

namespace tickforge {

namespace {

Strategy::Config apply_hw_exact(Strategy::Config cfg, bool hw_exact) {
    cfg.hw_exact = cfg.hw_exact || hw_exact;
    return cfg;
}

RiskCheck::Config apply_hw_exact(RiskCheck::Config cfg, bool hw_exact) {
    cfg.hw_exact = cfg.hw_exact || hw_exact;
    return cfg;
}

}  // namespace

Engine::Engine(const Config& config)
    : filter(config.filter),
      book(config.book),
      strategy(apply_hw_exact(config.strategy, config.hw_exact)),
      risk(apply_hw_exact(config.risk, config.hw_exact)),
      ouch(config.time_in_force, 1, config.hw_exact),
      clock_period_ns_(config.clock_period_ns),
      time_mode_(config.time_mode),
      saturating_counters_(config.saturating_counters) {
    if (time_mode_ == TimeMode::Timestamp && clock_period_ns_ == 0) {
        throw std::invalid_argument("clock_period_ns must be nonzero");
    }
    risk.set_kill_switch(config.kill_switch);
}

std::optional<Engine::Event> Engine::on_message(Bytes raw, std::uint64_t seq) {
    if (time_mode_ == TimeMode::ExplicitCycle) {
        throw std::logic_error("Engine is in ExplicitCycle mode; call on_message_at()");
    }
    const auto msg = decoder.decode(raw, seq);
    if (!msg) {
        return std::nullopt;
    }
    return process_decoded(*msg, msg->timestamp_ns / clock_period_ns_);
}

std::optional<Engine::Event> Engine::on_message_at(Bytes raw, std::uint64_t seq, std::uint64_t cycle) {
    const auto msg = decoder.decode(raw, seq);
    if (!msg) {
        return std::nullopt;
    }
    return process_decoded(*msg, cycle);
}

std::optional<Engine::Event> Engine::process_decoded(const ItchMsg& msg, std::uint64_t cycle) {
    const auto cmd = filter.process(msg);
    if (!cmd) {
        return std::nullopt;
    }
    Event event;
    event.timestamp_ns = msg.timestamp_ns;
    event.cycle = cycle;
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

bool Engine::on_gap_request(bool req_ready) {
    const bool req_free = !gap_req_pending_ || req_ready;
    if (req_free) {
        gap_req_pending_ = true;
        return true;
    }
    ++req_drop_cnt_;
    return false;
}

void Engine::flush_gap_request(bool req_ready) {
    if (req_ready) {
        gap_req_pending_ = false;
    }
}

std::uint64_t Engine::clamp_counter(std::uint64_t value) const {
    if (saturating_counters_ && value > 0xFFFF'FFFFULL) {
        return 0xFFFF'FFFFULL;
    }
    return value;
}

}  // namespace tickforge
