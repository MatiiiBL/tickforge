// tickforge_model: replays ITCH 5.0 through the reference model and emits the expected book updates.
#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "input.hpp"
#include "json.hpp"
#include "tickforge/engine.hpp"
#include "tickforge/eth_udp_parser.hpp"
#include "tickforge/moldudp64_parser.hpp"

namespace {

using namespace tickforge;
using tickforge::cli::ByteSource;
using tickforge::cli::json_member;
using tickforge::cli::JsonWriter;

constexpr std::string_view kUsage = R"(usage: tickforge_model [options] INPUT

Replays INPUT through the tickforge reference model. Simulation only.
INPUT is a file or "-" for stdin. The format is detected from the first byte:
  ITCH 5.0 binary   [2B big-endian length][message]..., plain or gzip
  frame JSONL       one {"hex": "<Ethernet frame>", "err": 0|1} object per line
                    optional keys: "beat_err": [0|1,...], "err_beat": k,
                    "rx_cycle": N (with --cycle-mode), "req_ready": 0|1

Symbols and input
  --symbols A,B,...        up to 8 tickers (default AAPL,MSFT,NVDA,AMZN,GOOGL,META,TSLA,AMD)
  --static-locate SYM=N    pre-load a stock locate code (repeatable)
  --start-halted           symbols start halted until an 'H' message with state T
  --max-msgs N             stop after N ITCH messages

Order book
  --unbounded              exact golden book (default)
  --bounded                hardware-exact book
  --order-sets N           order table sets, power of two (default 2048)
  --order-ways N           order table ways (default 4)
  --level-depth N          tracked price levels per symbol and side (default 64)

Frame input
  --dst-port N|any         UDP destination port filter (default 26400)
  --dst-ip A.B.C.D|any     destination IP filter (default any)
  --session NAME|any       MoldUDP64 session (default any: latch the first one seen)
  --seq-init N             first expected sequence number (default 1)
  --drop-on-gap            drop packets past a gap instead of continuing

Strategy, risk and OUCH (off unless --strategy is given)
  --strategy               enable the L1 imbalance strategy
  --imb-num N --imb-den N  imbalance threshold num/den (default 1/2)
  --min-depth N            minimum L1 bid+ask shares (default 100)
  --max-spread N           maximum spread, Price(4) units (default 10000)
  --order-qty N            order quantity (default 100)
  --cooldown N             per-symbol cooldown in cycles (default 0)
  --eval-on-any            evaluate on every book update, not only on BBO changes
  --no-edge-only           fire on every matching update, not only on signal edges
  --passive                price at the near side instead of crossing
  --trade-degraded         keep trading after book_degraded is set
  --kill                   hold the kill switch on
  --max-order-qty N        risk limit per order (default 1000)
  --max-pos N              symmetric position limit per symbol (default 10000)
  --price-min N            lower price limit, all symbols (default 0)
  --price-max N            upper price limit, all symbols (default 1999999900)
  --max-orders-per-win N   orders allowed per rate window, 0-16 (default 16)
  --rate-window N          rate window in cycles (default 125000)
  --no-rate-limit          disable the rate check
  --tif C                  OUCH time in force (default 0 = Day; 3 = IOC)
  --clock-ns N             cycle = ITCH timestamp / N, for cooldown and rate (default 8)
  --cycle-mode             explicit cycle/event mode (uses rx_cycle or beat-cycles pacing)
  --beat-cycles N          cycles per 64-bit beat in --cycle-mode without rx_cycle (default 8)
  --hw-exact               enable RTL-exact strategy, risk, and OUCH edge semantics
  --sat-counters           saturate emitted stat_* counters at 32 bits (UINT32_MAX)

Output
  --trace-jsonl OUT        one line per book update ("-" for stdout)
  --stats-json OUT         counters as JSON ("-" for stdout)
  --quiet                  no summary on stderr
  --help                   show this text
)";

struct UsageError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct Options {
    std::string input;
    std::string trace_path;
    std::string stats_path;
    std::vector<std::string> symbols{"AAPL", "MSFT", "NVDA", "AMZN", "GOOGL", "META", "TSLA", "AMD"};
    std::vector<std::pair<std::string, std::uint16_t>> static_locates;
    std::uint64_t max_msgs = UINT64_MAX;
    std::uint32_t beat_cycles = 8;
    bool quiet = false;
    Engine::Config engine;
    EthUdpParser::Config eth{.dst_ip = std::nullopt, .dst_port = std::uint16_t{26400}};
    MoldUdp64Parser::Config mold;
};

template <class T>
T parse_number(std::string_view flag, std::string_view text) {
    T value{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size()) {
        throw UsageError(std::string(flag) + ": invalid number '" + std::string(text) + "'");
    }
    return value;
}

std::vector<std::string> split(std::string_view text, char separator) {
    std::vector<std::string> parts;
    while (true) {
        const std::size_t end = text.find(separator);
        parts.emplace_back(text.substr(0, end));
        if (end == std::string_view::npos) {
            return parts;
        }
        text.remove_prefix(end + 1);
    }
}

std::uint32_t parse_ip(std::string_view flag, std::string_view text) {
    const auto parts = split(text, '.');
    if (parts.size() != 4) {
        throw UsageError(std::string(flag) + ": expected A.B.C.D");
    }
    std::uint32_t ip = 0;
    for (const auto& part : parts) {
        ip = (ip << 8) | parse_number<std::uint8_t>(flag, part);
    }
    return ip;
}

Session parse_session(std::string_view text) {
    if (text.empty() || text.size() > std::tuple_size_v<Session>) {
        throw UsageError("--session: expected 1 to 10 characters");
    }
    Session session;
    session.fill(' ');
    std::copy(text.begin(), text.end(), session.begin());
    return session;
}

Options parse_options(int argc, char** argv) {
    Options opt;
    int index = 1;
    std::string_view flag;
    const auto value = [&]() -> std::string_view {
        if (index >= argc) {
            throw UsageError(std::string(flag) + ": missing value");
        }
        return argv[index++];
    };
    const auto u8 = [&] { return parse_number<std::uint8_t>(flag, value()); };
    const auto u32 = [&] { return parse_number<std::uint32_t>(flag, value()); };

    while (index < argc) {
        flag = argv[index++];
        auto& book = opt.engine.book;
        auto& strategy = opt.engine.strategy;
        auto& risk = opt.engine.risk;
        if (flag == "--help") {
            std::cout << kUsage;
            std::exit(0);
        } else if (flag == "--symbols") {
            opt.symbols = split(value(), ',');
        } else if (flag == "--static-locate") {
            const auto parts = split(value(), '=');
            if (parts.size() != 2) {
                throw UsageError("--static-locate: expected SYM=N");
            }
            opt.static_locates.emplace_back(parts[0], parse_number<std::uint16_t>(flag, parts[1]));
        } else if (flag == "--start-halted") {
            opt.engine.filter.assume_trading_default = false;
        } else if (flag == "--max-msgs") {
            opt.max_msgs = parse_number<std::uint64_t>(flag, value());
        } else if (flag == "--unbounded") {
            book.bounded = false;
        } else if (flag == "--bounded") {
            book.bounded = true;
        } else if (flag == "--order-sets") {
            book.order_sets = u32();
        } else if (flag == "--order-ways") {
            book.order_ways = u32();
        } else if (flag == "--level-depth") {
            book.level_depth = u32();
        } else if (flag == "--dst-port") {
            const auto text = value();
            opt.eth.dst_port = text == "any" ? std::nullopt : std::optional(parse_number<std::uint16_t>(flag, text));
        } else if (flag == "--dst-ip") {
            const auto text = value();
            opt.eth.dst_ip = text == "any" ? std::nullopt : std::optional(parse_ip(flag, text));
        } else if (flag == "--session") {
            const auto text = value();
            opt.mold.session = text == "any" ? std::nullopt : std::optional(parse_session(text));
        } else if (flag == "--seq-init") {
            opt.mold.seq_init = parse_number<std::uint64_t>(flag, value());
        } else if (flag == "--drop-on-gap") {
            opt.mold.drop_on_gap = true;
        } else if (flag == "--strategy") {
            strategy.enabled = true;
        } else if (flag == "--imb-num") {
            strategy.imb_num = u8();
        } else if (flag == "--imb-den") {
            strategy.imb_den = u8();
        } else if (flag == "--min-depth") {
            strategy.min_depth = u32();
        } else if (flag == "--max-spread") {
            strategy.max_spread = u32();
        } else if (flag == "--order-qty") {
            strategy.order_qty = u32();
        } else if (flag == "--cooldown") {
            strategy.cooldown_cycles = u32();
        } else if (flag == "--eval-on-any") {
            strategy.eval_on_any = true;
        } else if (flag == "--no-edge-only") {
            strategy.edge_only = false;
        } else if (flag == "--passive") {
            strategy.aggressive = false;
        } else if (flag == "--trade-degraded") {
            strategy.halt_on_degraded = false;
        } else if (flag == "--kill") {
            opt.engine.kill_switch = true;
        } else if (flag == "--max-order-qty") {
            risk.max_order_qty = u32();
        } else if (flag == "--max-pos") {
            risk.max_pos = u32();
        } else if (flag == "--price-min") {
            risk.price_min.fill(u32());
        } else if (flag == "--price-max") {
            risk.price_max.fill(u32());
        } else if (flag == "--max-orders-per-win") {
            risk.max_orders_per_win = u8();
            if (risk.max_orders_per_win > RiskCheck::kRateSlots) {
                throw UsageError("--max-orders-per-win: maximum is 16");
            }
        } else if (flag == "--rate-window") {
            risk.rate_window_cycles = u32();
        } else if (flag == "--no-rate-limit") {
            risk.rate_en = false;
        } else if (flag == "--tif") {
            const auto text = value();
            if (text.size() != 1) {
                throw UsageError("--tif: expected one character");
            }
            opt.engine.time_in_force = text[0];
        } else if (flag == "--clock-ns") {
            opt.engine.clock_period_ns = u32();
        } else if (flag == "--cycle-mode") {
            opt.engine.time_mode = Engine::TimeMode::ExplicitCycle;
        } else if (flag == "--beat-cycles") {
            opt.beat_cycles = u32();
            if (opt.beat_cycles == 0) {
                throw UsageError("--beat-cycles: must be nonzero");
            }
        } else if (flag == "--hw-exact") {
            opt.engine.hw_exact = true;
        } else if (flag == "--sat-counters") {
            opt.engine.saturating_counters = true;
        } else if (flag == "--trace-jsonl") {
            opt.trace_path = value();
        } else if (flag == "--stats-json") {
            opt.stats_path = value();
        } else if (flag == "--quiet") {
            opt.quiet = true;
        } else if (flag.starts_with("--")) {
            throw UsageError("unknown option " + std::string(flag));
        } else if (opt.input.empty()) {
            opt.input = flag;
        } else {
            throw UsageError("more than one INPUT given");
        }
    }

    if (opt.input.empty()) {
        throw UsageError("INPUT is missing");
    }
    if (opt.engine.time_mode == Engine::TimeMode::Timestamp && opt.engine.clock_period_ns == 0) {
        throw UsageError("--clock-ns: must be nonzero in timestamp mode");
    }
    if (opt.symbols.size() > kNumSymbols) {
        throw UsageError("--symbols: at most 8 symbols");
    }
    auto& slots = opt.engine.filter.slots;
    for (std::size_t i = 0; i < opt.symbols.size(); ++i) {
        const std::string& name = opt.symbols[i];
        if (name.empty() || name.size() > 8) {
            throw UsageError("--symbols: '" + name + "' is not 1 to 8 characters");
        }
        for (std::size_t j = 0; j < i; ++j) {
            if (opt.symbols[j] == name) {
                throw UsageError("--symbols: duplicate " + name);
            }
        }
        slots[i].enabled = true;
        slots[i].name = pack_symbol(name);
    }
    for (const auto& [name, locate] : opt.static_locates) {
        const auto match = std::find(opt.symbols.begin(), opt.symbols.end(), name);
        if (match == opt.symbols.end()) {
            throw UsageError("--static-locate: " + name + " is not in --symbols");
        }
        slots[static_cast<std::size_t>(match - opt.symbols.begin())].static_locate = locate;
    }
    return opt;
}

class OutputFile {
public:
    explicit OutputFile(const std::string& path) : path_(path), file_(path == "-" ? stdout : std::fopen(path.c_str(), "wb")) {
        if (!file_) {
            throw std::runtime_error("cannot write " + path);
        }
    }
    OutputFile(const OutputFile&) = delete;
    OutputFile& operator=(const OutputFile&) = delete;
    ~OutputFile() {
        if (file_ && file_ != stdout) {
            std::fclose(file_);
        }
    }

    void write_line(const std::string& text) {
        std::fwrite(text.data(), 1, text.size(), file_);
        std::fputc('\n', file_);
    }
    // Flushes and reports any write failure, e.g. a full disk.
    void finish() {
        if (std::fflush(file_) != 0 || std::ferror(file_)) {
            throw std::runtime_error("write error on " + path_);
        }
    }

private:
    std::string path_;
    std::FILE* file_;
};

std::string hex_string(Bytes data) {
    std::string out;
    for (const std::uint8_t byte : data) {
        out.push_back("0123456789abcdef"[byte >> 4]);
        out.push_back("0123456789abcdef"[byte & 0xF]);
    }
    return out;
}

// 64-bit references are hex strings because JavaScript numbers lose precision above 2^53.
std::string hex_ref(std::uint64_t ref) {
    std::array<std::uint8_t, 8> bytes{};
    write_be<8>(bytes, 0, ref);
    return "0x" + hex_string(bytes);
}

std::string_view op_name(BookOp op) {
    switch (op) {
        case BookOp::Add: return "ADD";
        case BookOp::Exec: return "EXEC";
        case BookOp::Cancel: return "CANCEL";
        case BookOp::Delete: return "DELETE";
        case BookOp::Replace: return "REPLACE";
        case BookOp::Sys: return "SYS";
    }
    return "?";
}

std::string_view side_name(Side side) {
    return side == Side::Buy ? "B" : "S";
}

void write_levels(JsonWriter& json, const std::string& prefix, const std::array<LevelView, kTopK>& levels) {
    std::uint64_t valid = 0;
    for (std::size_t i = 0; i < kTopK; ++i) {
        valid |= std::uint64_t{levels[i].valid} << i;
    }
    json.field(prefix + "_valid", valid);
    json.begin_array(prefix + "_price");
    for (const auto& level : levels) json.element(level.price);
    json.end_array().begin_array(prefix + "_qty");
    for (const auto& level : levels) json.element(level.qty);
    json.end_array().begin_array(prefix + "_cnt");
    for (const auto& level : levels) json.element(level.order_cnt);
    json.end_array();
}

void write_event(JsonWriter& json, const Engine::Event& event, bool emit_cycle) {
    const BookCmd& cmd = event.cmd;
    const BookUpdate& update = event.update;
    json.begin_object();
    json.field("kind", std::string_view("book"));
    json.field("seq", update.seq);
    json.field("ts_ns", event.timestamp_ns);
    if (emit_cycle) {
        json.field("cycle", event.cycle);
    }
    json.field("msg_type", std::string_view(&update.msg_type, 1));
    json.field("op", op_name(cmd.op));
    json.field("sym_idx", std::uint64_t{update.sym_idx});
    json.field("stock", unpack_symbol(update.stock_symbol));
    if (cmd.op == BookOp::Add) {
        json.field("side", side_name(cmd.side));
    } else {
        json.null_field("side");
    }
    json.field("order_ref", hex_ref(cmd.order_ref));
    json.field("new_order_ref", hex_ref(cmd.new_order_ref));
    json.field("price", std::uint64_t{cmd.price});
    json.field("shares", std::uint64_t{cmd.shares});
    json.field("sym_halted", std::uint64_t{update.sym_halted});
    json.field("bbo_changed", std::uint64_t{update.bbo_changed});
    json.field("top5_changed", std::uint64_t{update.top5_changed});
    json.field("book_degraded", std::uint64_t{update.book_degraded});
    write_levels(json, "bid", update.top.bid);
    write_levels(json, "ask", update.top.ask);
    if (event.order) {
        json.begin_object("order");
        json.field("side", side_name(event.order->side));
        json.field("qty", std::uint64_t{event.order->qty});
        json.field("price", std::uint64_t{event.order->price});
        json.field("reject_reason", std::uint64_t{event.reject_reason});
        if (event.ouch) {
            json.field("user_ref", read_be<4>(*event.ouch, 1));
            json.field("ouch_hex", hex_string(*event.ouch));
        }
        json.end_object();
    }
    json.end_object();
}

void write_gap_request(JsonWriter& json, const GapRequest& request) {
    json.begin_object();
    json.field("kind", std::string_view("gap_request"));
    json.field("session", std::string_view(reinterpret_cast<const char*>(request.session.data()), request.session.size()));
    json.field("req_seq", request.seq);
    json.field("req_count", std::uint64_t{request.count});
    json.field("hex", hex_string(request.encode()));
    json.end_object();
}

class Replay {
public:
    explicit Replay(const Options& opt)
        : opt_(opt), engine_(opt.engine), eth_(opt.eth), mold_(opt.mold), source_(opt.input) {
        if (!opt.trace_path.empty()) {
            trace_ = std::make_unique<OutputFile>(opt.trace_path);
        }
    }

    void run() {
        const auto start = std::chrono::steady_clock::now();
        const auto first = source_.peek();
        frames_ = first == std::uint8_t{'{'};
        if (frames_) {
            run_frames();
        } else {
            run_itch();
        }
        if (trace_) {
            trace_->finish();
        }
        elapsed_s_ = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    }

    std::string stats_json() const;
    void print_summary() const;
    const std::string& input_error() const { return input_error_; }

private:
    void run_itch() {
        while (msgs_ < opt_.max_msgs) {
            const Bytes prefix = source_.take(2);
            if (prefix.empty()) {
                return;
            }
            const std::size_t length = prefix.size() == 2 ? read_be<2>(prefix, 0) : 0;
            const std::size_t prefix_size = prefix.size();  // `prefix` dies at the next take().
            const Bytes message = source_.take(length);
            if (prefix_size != 2 || message.size() != length) {
                input_error_ = "input ends inside message " + std::to_string(msgs_ + 1);
                return;
            }
            std::optional<std::uint64_t> cycle;
            if (opt_.engine.time_mode == Engine::TimeMode::ExplicitCycle) {
                wire_cycle_ += ((length + 7) / 8) * std::uint64_t{opt_.beat_cycles};
                cycle = wire_cycle_;
            }
            on_message(message, msgs_ + 1, cycle);
        }
    }

    void run_frames() {
        std::uint64_t line_number = 0;
        std::vector<std::uint8_t> frame;
        std::vector<std::uint8_t> beat_err;
        while (msgs_ < opt_.max_msgs) {
            const auto line = source_.line();
            if (!line) {
                return;
            }
            ++line_number;
            if (line->find_first_not_of(" \t\r") == std::string::npos) {
                continue;
            }
            bool rx_err = false;
            bool has_beat_err = false;
            bool req_ready = true;
            std::optional<std::uint64_t> rx_cycle;
            beat_err.clear();
            try {
                const auto hex = json_member(*line, "hex");
                if (!hex) {
                    throw std::runtime_error("no \"hex\" member");
                }
                decode_hex(*hex, frame);
                if (const auto err = json_member(*line, "err")) {
                    rx_err = parse_bool("err", *err);
                }
                const std::size_t n_beats = (frame.size() + 7) / 8;
                const auto arr = json_member(*line, "beat_err");
                const auto idx = json_member(*line, "err_beat");
                const bool has_arr = arr && *arr != "null";
                const bool has_idx = idx && *idx != "null";
                if (has_arr && has_idx) {
                    throw std::runtime_error("specify at most one of \"beat_err\" and \"err_beat\"");
                }
                if (has_arr) {
                    has_beat_err = true;
                    parse_beat_err_array(*arr, beat_err);
                    if (beat_err.size() > n_beats) {
                        throw std::runtime_error("\"beat_err\" length exceeds frame beat count");
                    }
                    const bool any_beat_err = std::any_of(beat_err.begin(), beat_err.end(),
                                                          [](std::uint8_t v) { return v != 0; });
                    if (rx_err && !any_beat_err) {
                        throw std::runtime_error("contradictory \"err\": 1 with clean \"beat_err\"");
                    }
                } else if (has_idx) {
                    has_beat_err = true;
                    const std::size_t err_idx = parse_number<std::size_t>("err_beat", *idx);
                    if (err_idx >= n_beats) {
                        throw std::runtime_error("\"err_beat\" out of range for frame");
                    }
                    beat_err.assign(n_beats, 0);
                    beat_err[err_idx] = 1;
                }
                if (const auto cyc = json_member(*line, "rx_cycle"); cyc && *cyc != "null") {
                    rx_cycle = parse_number<std::uint64_t>("rx_cycle", *cyc);
                    if (has_rx_cycle_ && *rx_cycle < last_rx_cycle_ &&
                        static_cast<std::uint32_t>(*rx_cycle - last_rx_cycle_) > 0x8000'0000u) {
                        throw std::runtime_error("\"rx_cycle\" decreased without 32-bit wrap");
                    }
                    has_rx_cycle_ = true;
                    last_rx_cycle_ = *rx_cycle;
                }
                if (const auto rr = json_member(*line, "req_ready"); rr && *rr != "null") {
                    req_ready = parse_bool("req_ready", *rr);
                }
            } catch (const std::runtime_error& error) {
                throw std::runtime_error("line " + std::to_string(line_number) + ": " + error.what());
            }
            std::optional<std::uint64_t> frame_cycle;
            if (opt_.engine.time_mode == Engine::TimeMode::ExplicitCycle) {
                if (rx_cycle) {
                    wire_cycle_ = *rx_cycle;
                    frame_cycle = *rx_cycle;
                } else {
                    wire_cycle_ += ((frame.size() + 7) / 8) * std::uint64_t{opt_.beat_cycles};
                    frame_cycle = wire_cycle_;
                }
            }
            on_frame(frame, rx_err, has_beat_err ? &beat_err : nullptr, frame_cycle, req_ready);
        }
    }

    static bool parse_bool(std::string_view key, std::string_view text) {
        if (text == "0" || text == "false" || text == "null") {
            return false;
        }
        if (text == "1" || text == "true") {
            return true;
        }
        throw std::runtime_error(std::string(key) + ": expected 0, 1, false, true, or null");
    }

    static void parse_beat_err_array(std::string_view text, std::vector<std::uint8_t>& out) {
        if (text.size() < 2 || text.front() != '[' || text.back() != ']') {
            throw std::runtime_error("\"beat_err\" must be a JSON array");
        }
        std::string_view body = text.substr(1, text.size() - 2);
        const auto trim = [](std::string_view sv) {
            while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) sv.remove_prefix(1);
            while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) sv.remove_suffix(1);
            return sv;
        };
        body = trim(body);
        if (body.empty()) {
            return;
        }
        while (true) {
            const std::size_t comma = body.find(',');
            const std::string_view elem = trim(body.substr(0, comma));
            if (elem == "0" || elem == "false") {
                out.push_back(0);
            } else if (elem == "1" || elem == "true") {
                out.push_back(1);
            } else {
                const auto val = parse_number<std::uint32_t>("beat_err", elem);
                out.push_back(val != 0 ? 1 : 0);
            }
            if (comma == std::string_view::npos) {
                return;
            }
            body.remove_prefix(comma + 1);
        }
    }

    static void decode_hex(std::string_view hex, std::vector<std::uint8_t>& out) {
        if (hex.size() % 2 != 0) {
            throw std::runtime_error("odd number of hex digits");
        }
        out.resize(hex.size() / 2);
        for (std::size_t i = 0; i < out.size(); ++i) {
            const char* digits = hex.data() + 2 * i;
            const auto [end, error] = std::from_chars(digits, digits + 2, out[i], 16);
            if (error != std::errc{} || end != digits + 2) {
                throw std::runtime_error("invalid hex digit");
            }
        }
    }

    void on_frame(Bytes frame, bool rx_err, const std::vector<std::uint8_t>* beat_err,
                  std::optional<std::uint64_t> cycle, bool req_ready) {
        const auto payload = beat_err ? eth_.parse_beats(frame, *beat_err) : eth_.parse(frame, rx_err);
        if (!payload) {
            engine_.flush_gap_request(req_ready);
            return;
        }
        const auto result = beat_err ? mold_.parse_beats(payload->data, payload->beat_err)
                                     : mold_.parse(payload->data, payload->err);
        if (result.request) {
            const bool accepted = engine_.on_gap_request(req_ready);
            if (accepted) {
                engine_.flush_gap_request(req_ready);  // Held high for the frame drains the 1-entry slot.
                if (trace_) {
                    json_.clear();
                    write_gap_request(json_, *result.request);
                    trace_->write_line(json_.str());
                }
            }
        } else {
            engine_.flush_gap_request(req_ready);
        }
        for (const RawMsg& message : result.messages) {
            if (msgs_ == opt_.max_msgs) {
                return;
            }
            on_message(message.data, message.seq, cycle);
        }
    }

    void on_message(Bytes raw, std::uint64_t seq, std::optional<std::uint64_t> cycle) {
        ++msgs_;
        const auto event = cycle ? engine_.on_message_at(raw, seq, *cycle) : engine_.on_message(raw, seq);
        if (event && trace_) {
            json_.clear();
            write_event(json_, *event, opt_.engine.time_mode == Engine::TimeMode::ExplicitCycle);
            trace_->write_line(json_.str());
        }
    }

    const Options& opt_;
    Engine engine_;
    EthUdpParser eth_;
    MoldUdp64Parser mold_;
    ByteSource source_;
    std::unique_ptr<OutputFile> trace_;
    JsonWriter json_;
    std::uint64_t msgs_ = 0;
    std::uint64_t wire_cycle_ = 0;
    std::uint64_t last_rx_cycle_ = 0;
    bool has_rx_cycle_ = false;
    bool frames_ = false;
    double elapsed_s_ = 0;
    std::string input_error_;
};

std::string Replay::stats_json() const {
    JsonWriter json;
    const auto clamp_stat = [&](std::string_view key, std::uint64_t value) {
        return key.starts_with("stat_") ? engine_.clamp_counter(value) : value;
    };
    const auto section = [&](std::string_view name, const auto& stats) {
        json.begin_object(name);
        stats.visit([&](std::string_view key, std::uint64_t value) { json.field(key, clamp_stat(key, value)); });
        json.end_object();
    };

    json.begin_object();
    json.begin_object("input");
    json.field("format", std::string_view(frames_ ? "frames" : "itch"));
    json.field("messages", msgs_);
    json.field("error", input_error_);
    json.end_object();

    const auto& book = opt_.engine.book;
    json.begin_object("config");
    json.field("bounded", std::uint64_t{book.bounded});
    if (book.bounded) {
        json.field("order_sets", std::uint64_t{book.order_sets});
        json.field("order_ways", std::uint64_t{book.order_ways});
        json.field("level_depth", std::uint64_t{book.level_depth});
    }
    json.end_object();

    if (frames_) {
        section("eth", eth_.stats());
        json.begin_object("mold");
        mold_.stats().visit(
            [&](std::string_view key, std::uint64_t value) { json.field(key, clamp_stat(key, value)); });
        json.field("stat_req_drop_cnt", engine_.req_drop_cnt());
        json.end_object();
    }
    section("decoder", engine_.decoder.stats());
    json.begin_object("messages_by_type");
    for (const char type : kItchTypes) {
        json.field(std::string_view(&type, 1), engine_.clamp_counter(engine_.decoder.type_count(type)));
    }
    json.end_object();
    section("filter", engine_.filter.stats());
    section("book", engine_.book.stats());
    json.begin_object("max_levels_per_side");
    for (std::size_t i = 0; i < opt_.symbols.size(); ++i) {
        json.begin_object(opt_.symbols[i]);
        json.field("bid", std::uint64_t{engine_.book.max_level_count(i, Side::Buy)});
        json.field("ask", std::uint64_t{engine_.book.max_level_count(i, Side::Sell)});
        json.end_object();
    }
    json.end_object();
    if (opt_.engine.strategy.enabled) {
        section("strategy", engine_.strategy.stats());
        section("risk", engine_.risk.stats());
        json.begin_object("position");
        for (std::size_t i = 0; i < opt_.symbols.size(); ++i) {
            json.field(opt_.symbols[i], engine_.risk.position(i));
        }
        json.end_object();
        section("ouch", engine_.ouch.stats());
    }
    json.end_object();
    return json.str();
}

void Replay::print_summary() const {
    const auto& decoder = engine_.decoder.stats();
    const auto& filter = engine_.filter.stats();
    const auto& book = engine_.book.stats();
    const auto row = [](const char* name, std::uint64_t value) {
        std::fprintf(stderr, "  %-22s %llu\n", name, static_cast<unsigned long long>(value));
    };
    const auto& config = opt_.engine.book;
    if (config.bounded) {
        std::fprintf(stderr, "tickforge_model: bounded book, %u sets x %u ways, %u levels per side\n",
                     config.order_sets, config.order_ways, config.level_depth);
    } else {
        std::fprintf(stderr, "tickforge_model: unbounded golden book\n");
    }
    row("messages", msgs_);
    row("decoded", decoder.decoded);
    row("decode rejects", decoder.unknown_type + decoder.bad_len + decoder.bad_field);
    row("book commands", filter.pass);
    row("live orders", book.live_orders);
    row("peak live orders", book.peak_orders);
    row("order misses", book.order_miss);
    if (config.bounded) {
        row("set collisions", book.collision);
        row("table full", book.table_full);
        row("level overflows", book.level_overflow);
        row("level evictions", book.level_evict);
        row("level misses", book.level_miss);
        row("book degraded", book.book_degraded);
    }
    std::fprintf(stderr, "  max levels (bid/ask)  ");
    for (std::size_t i = 0; i < opt_.symbols.size(); ++i) {
        std::fprintf(stderr, " %s %zu/%zu", opt_.symbols[i].c_str(), engine_.book.max_level_count(i, Side::Buy),
                     engine_.book.max_level_count(i, Side::Sell));
    }
    std::fprintf(stderr, "\n");
    if (frames_) {
        const auto& mold = mold_.stats();
        row("frames", eth_.stats().rx_pkt);
        row("frames passed", eth_.stats().udp_pass);
        row("sequence gaps", mold.gap);
        row("duplicate messages", mold.dup_msg);
    }
    if (opt_.engine.strategy.enabled) {
        row("orders generated", engine_.strategy.stats().buy_sig + engine_.strategy.stats().sell_sig);
        row("risk passed", engine_.risk.stats().pass);
        row("risk rejected", engine_.risk.stats().reject);
        row("OUCH messages", engine_.ouch.stats().tx_order);
    }
    std::fprintf(stderr, "  %-22s %.3f s\n", "elapsed", elapsed_s_);
}

}  // namespace

int main(int argc, char** argv) {
    try {
        const Options opt = parse_options(argc, argv);
        Replay replay(opt);
        replay.run();
        if (!opt.stats_path.empty()) {
            OutputFile stats(opt.stats_path);
            stats.write_line(replay.stats_json());
            stats.finish();
        }
        if (!opt.quiet) {
            replay.print_summary();
        }
        if (!replay.input_error().empty()) {
            std::cerr << "tickforge_model: " << replay.input_error() << '\n';
            return 1;
        }
        return 0;
    } catch (const UsageError& error) {
        std::cerr << "tickforge_model: " << error.what() << "\nTry --help.\n";
        return 2;
    } catch (const std::exception& error) {
        std::cerr << "tickforge_model: " << error.what() << '\n';
        return 1;
    }
}
