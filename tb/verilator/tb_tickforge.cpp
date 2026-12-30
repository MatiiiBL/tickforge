// End-to-end Verilator differential harness for tickforge_m1_top and tickforge_top.
// Compares RTL output after every single book update, every MoldUDP64 gap request, every risk
// rejection, every emitted 47-byte OUCH 5.0 Enter Order, and every module counter against the
// C++20 reference model (libtickforge.a).
//
// Also asserts valid/ready payload stability on req_*, bk_*, and tx_*, and measures exact
// headline wire-beat latency externally from seq -> last-byte RX cycle (never relying solely on
// internal rx_ts, which can stamp carried-over words up to one RX beat late).
//
// Build with -DTF_MODE_M1 for tickforge_m1_top, or -DTF_MODE_FULL for tickforge_top.
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <iostream>
#include <random>
#include <sstream>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

#ifdef TF_MODE_M1
#include "Vtickforge_m1_top.h"
using DutT = Vtickforge_m1_top;
#else
#include "Vtickforge_top.h"
using DutT = Vtickforge_top;
#endif
#include "verilated.h"

#include "tickforge/eth_udp_parser.hpp"
#include "tickforge/itch_decoder.hpp"
#include "tickforge/moldudp64_parser.hpp"
#include "tickforge/order_book.hpp"
#include "tickforge/strategy_risk_ouch.hpp"
#include "tickforge/symbol_filter.hpp"

namespace {

using namespace tickforge;

void set_bits(uint32_t* words, int bit_off, uint64_t val, int bits) {
    for (int b = 0; b < bits; ++b) {
        int dst = bit_off + b;
        if ((val >> b) & 1ULL) words[dst / 32] |= (1U << (dst % 32));
        else                   words[dst / 32] &= ~(1U << (dst % 32));
    }
}

uint64_t get_bits(const uint32_t* words, int bit_off, int bits) {
    uint64_t out = 0;
    for (int b = 0; b < bits; ++b) {
        int src = bit_off + b;
        if ((words[src / 32] >> (src % 32)) & 1U) out |= (1ULL << b);
    }
    return out;
}

void set_bytes_be(uint32_t* words, int nbytes, const uint8_t* data) {
    std::memset(words, 0, sizeof(uint32_t) * ((nbytes * 8 + 31) / 32));
    for (int i = 0; i < nbytes; ++i) {
        set_bits(words, (nbytes - 1 - i) * 8, data[i], 8);
    }
}

std::array<uint8_t, 10> get_bytes_be10(const uint32_t* words) {
    std::array<uint8_t, 10> out{};
    for (int i = 0; i < 10; ++i) {
        out[i] = static_cast<uint8_t>(get_bits(words, (9 - i) * 8, 8));
    }
    return out;
}

BookUpdate unpack_book_update(const uint32_t* src, uint32_t& rx_ts) {
    BookUpdate u{};
    int off = 0;
    for (int i = 0; i < 5; ++i) { u.top.ask[i].order_cnt = static_cast<uint16_t>(get_bits(src, off, 16)); off += 16; }
    for (int i = 0; i < 5; ++i) { u.top.ask[i].qty       = static_cast<uint32_t>(get_bits(src, off, 32)); off += 32; }
    for (int i = 0; i < 5; ++i) { u.top.ask[i].price     = static_cast<uint32_t>(get_bits(src, off, 32)); off += 32; }
    for (int i = 0; i < 5; ++i) { u.top.ask[i].valid     = (get_bits(src, off, 1) != 0); off += 1; }
    for (int i = 0; i < 5; ++i) { u.top.bid[i].order_cnt = static_cast<uint16_t>(get_bits(src, off, 16)); off += 16; }
    for (int i = 0; i < 5; ++i) { u.top.bid[i].qty       = static_cast<uint32_t>(get_bits(src, off, 32)); off += 32; }
    for (int i = 0; i < 5; ++i) { u.top.bid[i].price     = static_cast<uint32_t>(get_bits(src, off, 32)); off += 32; }
    for (int i = 0; i < 5; ++i) { u.top.bid[i].valid     = (get_bits(src, off, 1) != 0); off += 1; }
    u.book_degraded = (get_bits(src, off, 1) != 0); off += 1;
    u.top5_changed  = (get_bits(src, off, 1) != 0); off += 1;
    u.bbo_changed   = (get_bits(src, off, 1) != 0); off += 1;
    u.msg_type      = static_cast<char>(get_bits(src, off, 8)); off += 8;
    rx_ts           = static_cast<uint32_t>(get_bits(src, off, 32)); off += 32;
    u.seq           = get_bits(src, off, 64); off += 64;
    u.sym_halted    = (get_bits(src, off, 1) != 0); off += 1;
    u.stock_symbol  = get_bits(src, off, 64); off += 64;
    u.sym_idx       = static_cast<uint8_t>(get_bits(src, off, 3)); off += 3;
    return u;
}

uint16_t ones_comp_checksum(const uint8_t* data, size_t len) {
    uint32_t sum = 0;
    for (size_t i = 0; i < len; i += 2) {
        sum += (static_cast<uint32_t>(data[i]) << 8) | data[i + 1];
    }
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return static_cast<uint16_t>(~sum & 0xFFFF);
}

std::vector<uint8_t> build_eth_mold_frame(const std::array<uint8_t, 10>& session,
                                          uint64_t seq,
                                          const std::vector<std::vector<uint8_t>>& msgs,
                                          uint16_t pkt_id = 0) {
    std::vector<uint8_t> mold;
    mold.reserve(1400);
    mold.insert(mold.end(), session.begin(), session.end());
    for (int s = 56; s >= 0; s -= 8) mold.push_back(static_cast<uint8_t>((seq >> s) & 0xFF));
    uint16_t cnt = static_cast<uint16_t>(msgs.size());
    mold.push_back(static_cast<uint8_t>(cnt >> 8));
    mold.push_back(static_cast<uint8_t>(cnt & 0xFF));
    for (const auto& m : msgs) {
        uint16_t l = static_cast<uint16_t>(m.size());
        mold.push_back(static_cast<uint8_t>(l >> 8));
        mold.push_back(static_cast<uint8_t>(l & 0xFF));
        mold.insert(mold.end(), m.begin(), m.end());
    }

    std::vector<uint8_t> frame(14 + 20 + 8, 0);
    frame[0] = 0x01; frame[1] = 0x00; frame[2] = 0x5E; frame[3] = 0x7C; frame[4] = 0x00; frame[5] = 0x01;
    frame[6] = 0x02; frame[11] = 0x01;
    frame[12] = 0x08; frame[13] = 0x00;
    uint16_t udp_len = static_cast<uint16_t>(8 + mold.size());
    uint16_t ip_len  = static_cast<uint16_t>(20 + udp_len);
    frame[14] = 0x45;
    frame[16] = static_cast<uint8_t>(ip_len >> 8); frame[17] = static_cast<uint8_t>(ip_len & 0xFF);
    frame[18] = static_cast<uint8_t>(pkt_id >> 8); frame[19] = static_cast<uint8_t>(pkt_id & 0xFF);
    frame[20] = 0x40;
    frame[22] = 1; frame[23] = 17;
    frame[26] = 192; frame[27] = 0; frame[28] = 2; frame[29] = 1;
    frame[30] = 233; frame[31] = 252; frame[32] = 0; frame[33] = 1;
    uint16_t cs = ones_comp_checksum(&frame[14], 20);
    frame[24] = static_cast<uint8_t>(cs >> 8); frame[25] = static_cast<uint8_t>(cs & 0xFF);
    frame[34] = static_cast<uint8_t>(30000 >> 8); frame[35] = static_cast<uint8_t>(30000 & 0xFF);
    frame[36] = static_cast<uint8_t>(26400 >> 8); frame[37] = static_cast<uint8_t>(26400 & 0xFF);
    frame[38] = static_cast<uint8_t>(udp_len >> 8); frame[39] = static_cast<uint8_t>(udp_len & 0xFF);
    frame.insert(frame.end(), mold.begin(), mold.end());
    if (frame.size() < 60) frame.resize(60, 0);
    return frame;
}

std::vector<uint8_t> hex_to_bytes(const std::string& hex) {
    std::vector<uint8_t> out;
    out.reserve(hex.size() / 2);
    auto nib = [](char c) -> uint8_t {
        if (c >= '0' && c <= '9') return static_cast<uint8_t>(c - '0');
        if (c >= 'a' && c <= 'f') return static_cast<uint8_t>(c - 'a' + 10);
        return static_cast<uint8_t>(c - 'A' + 10);
    };
    for (size_t i = 0; i + 1 < hex.size(); i += 2) {
        out.push_back(static_cast<uint8_t>((nib(hex[i]) << 4) | nib(hex[i + 1])));
    }
    return out;
}

bool parse_frame_jsonl_line(const std::string& line, std::vector<uint8_t>& frame, bool& err) {
    auto hp = line.find("\"hex\":\"");
    if (hp == std::string::npos) return false;
    hp += 7;
    auto he = line.find('"', hp);
    if (he == std::string::npos) return false;
    frame = hex_to_bytes(line.substr(hp, he - hp));
    auto ep = line.find("\"err\":");
    err = (ep != std::string::npos && line[ep + 6] == '1');
    return true;
}

std::vector<std::string> split_csv(const std::string& s) {
    std::vector<std::string> out;
    std::stringstream ss(s);
    std::string tok;
    while (std::getline(ss, tok, ',')) {
        if (!tok.empty()) out.push_back(tok);
    }
    return out;
}

struct FrameItem {
    std::vector<uint8_t> bytes;
    bool err = false;
    std::vector<std::pair<size_t, uint64_t>> msg_ends;
};

void annotate_msg_ends(FrameItem& fi) {
    const auto& f = fi.bytes;
    if (f.size() < 42 || f[12] != 0x08 || f[13] != 0x00) return;
    uint8_t ver = f[14] >> 4;
    size_t ihl = (f[14] & 0x0F) * 4;
    if (ver != 4 || ihl < 20 || f.size() < 14 + ihl + 8 || f[23] != 17) return;
    size_t udp_off = 14 + ihl;
    size_t udp_len = (size_t(f[udp_off + 4]) << 8) | f[udp_off + 5];
    size_t pay_off = udp_off + 8;
    if (udp_len < 8 || pay_off + 20 > f.size()) return;
    size_t pay_end = std::min(f.size(), pay_off + udp_len - 8);
    if (pay_off + 20 > pay_end) return;
    uint64_t seq = 0;
    for (int i = 0; i < 8; ++i) seq = (seq << 8) | f[pay_off + 10 + i];
    uint16_t cnt = (uint16_t(f[pay_off + 18]) << 8) | f[pay_off + 19];
    if (cnt == 0 || cnt == 0xFFFF) return;
    size_t off = pay_off + 20;
    for (uint16_t i = 0; i < cnt; ++i) {
        if (off + 2 > pay_end) break;
        uint16_t ml = (uint16_t(f[off]) << 8) | f[off + 1];
        if (ml == 0 || ml > 50 || off + 2 + ml > pay_end) break;
        fi.msg_ends.push_back({off + 2 + ml - 1, seq + i});
        off += 2 + ml;
    }
}

void tick(DutT& dut) {
    dut.clk = 0;
    dut.eval();
    dut.clk = 1;
    dut.eval();
}

void check_book_eq(const BookUpdate& rtl, const BookUpdate& mod, uint64_t idx) {
    bool ok = (rtl.sym_idx == mod.sym_idx) &&
              (rtl.stock_symbol == mod.stock_symbol) &&
              (rtl.sym_halted == mod.sym_halted) &&
              (rtl.seq == mod.seq) &&
              (rtl.msg_type == mod.msg_type) &&
              (rtl.bbo_changed == mod.bbo_changed) &&
              (rtl.top5_changed == mod.top5_changed) &&
              (rtl.book_degraded == mod.book_degraded) &&
              (rtl.top == mod.top);
    if (!ok) {
        std::cerr << "FAIL book update #" << idx << " seq=" << rtl.seq << " (mod=" << mod.seq << ")"
                  << " type=" << rtl.msg_type << " (mod=" << mod.msg_type << ")"
                  << " sym=" << int(rtl.sym_idx) << " (mod=" << int(mod.sym_idx) << ")"
                  << " halted=" << rtl.sym_halted << "/" << mod.sym_halted
                  << " bbo_chg=" << rtl.bbo_changed << "/" << mod.bbo_changed
                  << " top5_chg=" << rtl.top5_changed << "/" << mod.top5_changed
                  << " deg=" << rtl.book_degraded << "/" << mod.book_degraded << "\n";
        std::exit(1);
    }
}

void check_eq_u64(const char* name, uint64_t rtl, uint64_t mod, int& errs) {
    if (rtl != mod) {
        std::cerr << "  FAIL stat " << name << ": rtl=" << rtl << " mod=" << mod << "\n";
        ++errs;
    }
}

void write_replay_json(const std::string& path,
                       const std::vector<std::string>& symbols,
                       const std::vector<std::string>& events_json,
                       const std::vector<uint32_t>& lat_first,
                       const std::vector<uint32_t>& lat_last,
                       const std::string& summary_json) {
    std::ofstream out(path);
    out << "{\n\"symbols\":[";
    for (size_t i = 0; i < symbols.size(); ++i) {
        if (i) out << ",";
        out << "\"" << symbols[i] << "\"";
    }
    out << "],\n\"summary\":" << summary_json << ",\n\"lat_first_cycles\":[";
    for (size_t i = 0; i < lat_first.size(); ++i) {
        if (i) out << ",";
        out << lat_first[i];
    }
    out << "],\n\"lat_last_cycles\":[";
    for (size_t i = 0; i < lat_last.size(); ++i) {
        if (i) out << ",";
        out << lat_last[i];
    }
    out << "],\n\"events\":[\n";
    for (size_t i = 0; i < events_json.size(); ++i) {
        if (i) out << ",\n";
        out << events_json[i];
    }
    out << "\n]}\n";
}

}  // namespace

int main(int argc, char** argv) {
    Verilated::commandArgs(argc, argv);

    std::string frames_path, itch_path, replay_path;
    std::vector<std::string> symbols = {"AAPL"};
    bool bounded = true;
    bool backpressure = false;
    bool line_rate = false;
    bool enable_strat = false;
    bool skip_stats_check = false;
    size_t max_msgs = 0;
    size_t max_events_dump = 2000;
    uint32_t order_sets = 2048, order_ways = 4, level_depth = 64;
    uint32_t imb_num = 1, imb_den = 2, min_depth = 10000, max_spread = 1000, order_qty = 100;
    uint32_t max_order_qty = 1000, max_pos = 300, price_max = 5000000, max_orders_win = 2, rate_win = 125000;
    uint32_t cooldown = 0;
    uint32_t seed = 1;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string { return (i + 1 < argc) ? argv[++i] : ""; };
        if (a == "--frames") frames_path = next();
        else if (a == "--itch") itch_path = next();
        else if (a == "--symbols") symbols = split_csv(next());
        else if (a == "--replay-json") replay_path = next();
        else if (a == "--max-msgs") max_msgs = std::stoull(next());
        else if (a == "--max-events-dump") max_events_dump = std::stoull(next());
        else if (a == "--backpressure") backpressure = true;
        else if (a == "--line-rate") line_rate = true;
        else if (a == "--strategy") enable_strat = true;
        else if (a == "--unbounded") bounded = false;
        else if (a == "--bounded") bounded = true;
        else if (a == "--order-sets") order_sets = std::stoul(next());
        else if (a == "--order-ways") order_ways = std::stoul(next());
        else if (a == "--level-depth") level_depth = std::stoul(next());
        else if (a == "--imb-num") imb_num = std::stoul(next());
        else if (a == "--imb-den") imb_den = std::stoul(next());
        else if (a == "--min-depth") min_depth = std::stoul(next());
        else if (a == "--max-spread") max_spread = std::stoul(next());
        else if (a == "--order-qty") order_qty = std::stoul(next());
        else if (a == "--max-order-qty") max_order_qty = std::stoul(next());
        else if (a == "--max-pos") max_pos = std::stoul(next());
        else if (a == "--price-max") price_max = std::stoul(next());
        else if (a == "--max-orders-per-win") max_orders_win = std::stoul(next());
        else if (a == "--rate-window") rate_win = std::stoul(next());
        else if (a == "--cooldown") cooldown = std::stoul(next());
        else if (a == "--seed") seed = std::stoul(next());
        else if (a == "--skip-stats-check") skip_stats_check = true;
    }

    if (frames_path.empty() && itch_path.empty()) {
        std::cerr << "Usage: tb_tickforge (--frames FILE | --itch FILE|-) [--symbols ...]\n";
        return 2;
    }

    std::array<uint8_t, 10> session{};
    std::memcpy(session.data(), "TICKFORGE1", 10);

    // Reference model pipeline
    EthUdpParser eth_m({.dst_ip = 0xE9FC0001U, .dst_port = uint16_t{26400}});
    MoldUdp64Parser mold_m({.session = session, .seq_init = 1, .drop_on_gap = false});
    ItchDecoder dec_m;
    SymbolFilter::Config fcfg;
    fcfg.assume_trading_default = true;
    for (size_t i = 0; i < symbols.size() && i < 8; ++i) {
        fcfg.slots[i].enabled = true;
        fcfg.slots[i].name = pack_symbol(symbols[i]);
    }
    SymbolFilter flt_m(fcfg);
    OrderBook::Config bcfg;
    bcfg.bounded = bounded;
    bcfg.order_sets = order_sets;
    bcfg.order_ways = order_ways;
    bcfg.level_depth = level_depth;
    OrderBook bk_m(bcfg);

    Strategy::Config scfg;
    scfg.enabled = enable_strat;
    scfg.halt_on_degraded = true;
    scfg.eval_on_any = false;
    scfg.edge_only = true;
    scfg.aggressive = true;
    scfg.imb_num = static_cast<uint8_t>(imb_num);
    scfg.imb_den = static_cast<uint8_t>(imb_den);
    scfg.min_depth = min_depth;
    scfg.max_spread = max_spread;
    scfg.order_qty = order_qty;
    scfg.cooldown_cycles = cooldown;
    Strategy strat_m(scfg);

    RiskCheck::Config rcfg;
    rcfg.max_order_qty = max_order_qty;
    rcfg.max_pos = max_pos;
    rcfg.price_min.fill(0);
    rcfg.price_max.fill(price_max);
    rcfg.rate_en = true;
    rcfg.max_orders_per_win = static_cast<uint8_t>(max_orders_win);
    rcfg.rate_window_cycles = rate_win;
    RiskCheck risk_m(rcfg);

    OuchEncoder ouch_m('0', 1);

    std::deque<BookUpdate> exp_updates;
    std::deque<GapRequest> exp_reqs;
    std::vector<FrameItem> frames;

    auto process_frame_model = [&](const FrameItem& fi) {
        std::vector<uint8_t> beat_err;
        if (fi.err && !fi.bytes.empty()) {
            beat_err.assign((fi.bytes.size() + 7) / 8, 0);
            beat_err.back() = 1;
        }
        auto udp = fi.err ? eth_m.parse_beats(fi.bytes, beat_err) : eth_m.parse_beats(fi.bytes, {});
        if (!udp) return;
        auto mres = mold_m.parse_beats(udp->data, udp->beat_err);
        if (mres.request) exp_reqs.push_back(*mres.request);
        for (const auto& raw : mres.messages) {
            auto im = dec_m.decode(raw.data, raw.seq);
            if (!im) continue;
            auto cmd = flt_m.process(*im);
            if (!cmd) continue;
            exp_updates.push_back(bk_m.process(*cmd));
        }
    };

    if (!frames_path.empty()) {
        std::ifstream in(frames_path);
        if (!in) { std::cerr << "Cannot open " << frames_path << "\n"; return 2; }
        std::string line;
        while (std::getline(in, line)) {
            if (line.empty()) continue;
            FrameItem fi;
            if (!parse_frame_jsonl_line(line, fi.bytes, fi.err)) continue;
            annotate_msg_ends(fi);
            frames.push_back(std::move(fi));
        }
    } else {
        std::istream* inp = &std::cin;
        std::ifstream fin;
        if (itch_path != "-") {
            fin.open(itch_path, std::ios::binary);
            if (!fin) { std::cerr << "Cannot open " << itch_path << "\n"; return 2; }
            inp = &fin;
        }
        uint64_t seq = 1, msgs_read = 0;
        uint16_t pkt_id = 0;
        std::vector<std::vector<uint8_t>> batch;
        size_t batch_bytes = 20;
        auto flush_batch = [&]() {
            if (batch.empty()) return;
            FrameItem fi;
            fi.bytes = build_eth_mold_frame(session, seq, batch, pkt_id++);
            fi.err = false;
            annotate_msg_ends(fi);
            seq += batch.size();
            batch.clear();
            batch_bytes = 20;
            frames.push_back(std::move(fi));
        };
        uint8_t lbuf[2];
        while (inp->read(reinterpret_cast<char*>(lbuf), 2)) {
            uint16_t len = (uint16_t(lbuf[0]) << 8) | lbuf[1];
            std::vector<uint8_t> msg(len);
            if (!inp->read(reinterpret_cast<char*>(msg.data()), len)) break;
            if (batch_bytes + 2 + len > 1400) flush_batch();
            batch.push_back(std::move(msg));
            batch_bytes += 2 + len;
            ++msgs_read;
            if (max_msgs && msgs_read >= max_msgs) break;
        }
        flush_batch();
    }
    if (frames.empty()) {
        std::cerr << "Error: no input frames parsed\n";
        return 2;
    }

    // Configure DUT
    DutT dut;
    dut.rst = 1;
    dut.cfg_filter_ip_en = 1;
    dut.cfg_dst_ip = 0xE9FC0001U;
    dut.cfg_filter_port_en = 1;
    dut.cfg_dst_port = 26400;
    set_bytes_be(dut.cfg_session_id.data(), 10, session.data());
    dut.cfg_session_lock_en = 1;
    dut.cfg_seq_init_en = 1;
    dut.cfg_seq_init = 1;
    dut.cfg_drop_on_gap = 0;
    uint8_t sym_en = 0;
    std::memset(dut.cfg_sym_name.data(), 0, sizeof(dut.cfg_sym_name));
    std::memset(dut.cfg_static_locate.data(), 0, sizeof(dut.cfg_static_locate));
    for (size_t i = 0; i < symbols.size() && i < 8; ++i) {
        sym_en |= static_cast<uint8_t>(1U << i);
        set_bits(dut.cfg_sym_name.data(), static_cast<int>(i * 64), pack_symbol(symbols[i]), 64);
    }
    dut.cfg_sym_en = sym_en;
    dut.cfg_static_locate_en = 0;
    dut.cfg_assume_trading_default = 1;
    dut.rx_valid = 0;
    dut.rx_tdata = 0;
    dut.rx_tkeep = 0;
    dut.rx_tlast = 0;
    dut.rx_tuser_err = 0;
    dut.req_ready = 1;

#ifdef TF_MODE_M1
    dut.bk_ready = 1;
#else
    dut.cfg_strat_en = enable_strat;
    dut.cfg_halt_on_degraded = 1;
    dut.cfg_eval_on_any = 0;
    dut.cfg_edge_only = 1;
    dut.cfg_aggressive = 1;
    dut.cfg_imb_num = imb_num;
    dut.cfg_imb_den = imb_den;
    dut.cfg_min_depth = min_depth;
    dut.cfg_max_spread = max_spread;
    dut.cfg_order_qty = order_qty;
    dut.cfg_cooldown_cycles = cooldown;
    dut.cfg_kill_switch = 0;
    dut.cfg_kill_clear = 0;
    dut.cfg_max_order_qty = max_order_qty;
    dut.cfg_max_pos = max_pos;
    for (int i = 0; i < 8; ++i) {
        dut.cfg_price_min[i] = 0;
        dut.cfg_price_max[i] = price_max;
    }
    dut.cfg_rate_en = 1;
    dut.cfg_max_orders_per_win = max_orders_win;
    dut.cfg_rate_window_cycles = rate_win;
    dut.cfg_tif = '0';
    dut.tx_ready = 1;
#endif

    for (int i = 0; i < 4; ++i) tick(dut);
    dut.rst = 0;

    int init_cycles = 0;
    while (!dut.bk_init_done) {
        tick(dut);
        if (++init_cycles > 20000) {
            std::cerr << "FAIL: bk_init_done never asserted\n";
            return 1;
        }
    }

    std::mt19937_64 rng(seed);
    size_t fidx = 0, byte_off = 0, model_fidx = 0;
    uint64_t bk_seen = 0, ouch_seen = 0, req_seen = 0, rej_seen = 0;
    int line_wait = 0, drain_cycles = 0;
    uint32_t rx_beats_sent = 0, max_fifo_cnt = 0;

    std::unordered_map<uint64_t, uint32_t> rx_last_byte_cyc;
    std::vector<uint32_t> bk_lats, ouch_lat_first, ouch_lat_last;
    std::vector<std::string> replay_events;
    std::vector<uint8_t> cur_ouch;
    uint32_t cur_ouch_first_cyc = 0;
    bool in_ouch_pkt = false;

    // Downstream WP D expected queues (scheduled at exact RTL evaluation cycles when tx_ready == 1)
    std::deque<std::pair<uint64_t, BookUpdate>> strat_s1_q, strat_s2_q;
    std::deque<std::pair<uint64_t, OrderReq>> risk_s1_q;
    std::deque<std::tuple<uint8_t, uint64_t, uint8_t>> exp_rejs;
    std::deque<std::tuple<OuchBytes, uint64_t, uint32_t>> exp_ouch;
    uint32_t ouch_next_accept_cyc = 0;

    // Handshake stability trackers
    bool prev_req_hold = false;
    std::tuple<std::array<uint8_t, 10>, uint64_t, uint16_t> prev_req_sig{};
#ifdef TF_MODE_M1
    bool prev_bk_hold = false;
    std::array<uint32_t, 31> prev_bk_sig{};
#else
    bool prev_tx_hold = false;
    std::tuple<uint64_t, uint8_t, bool, uint32_t, uint32_t, uint64_t> prev_tx_sig{};
#endif

    while (true) {
        while (model_fidx < frames.size() && model_fidx <= fidx + 2) {
            process_frame_model(frames[model_fidx++]);
        }

        if (backpressure) {
            dut.req_ready = (rng() % 3 != 0);
#ifdef TF_MODE_M1
            dut.bk_ready = (rng() % 5 != 0);
#else
            dut.tx_ready = (rng() % 5 != 0);
#endif
        }

        bool drive = false;
        uint64_t w = 0;
        uint8_t keep = 0;
        bool last = false, err = false;
        size_t chunk = 0;

        if (fidx < frames.size()) {
            bool paced_ok = (!line_rate || line_wait == 0);
            bool bubble_ok = (!backpressure || (rng() % 4 != 0));
            if (paced_ok && bubble_ok) {
                drive = true;
                const auto& fi = frames[fidx];
                chunk = std::min<size_t>(8, fi.bytes.size() - byte_off);
                for (size_t i = 0; i < chunk; ++i) {
                    w |= (uint64_t(fi.bytes[byte_off + i]) << (8 * (7 - i)));
                    keep |= uint8_t(1U << (7 - i));
                }
                last = (byte_off + chunk == fi.bytes.size());
                err = fi.err && last;
            }
        }

        dut.rx_valid = drive;
        dut.rx_tdata = w;
        dut.rx_tkeep = keep;
        dut.rx_tlast = last;
        dut.rx_tuser_err = err;
        dut.eval();

        // Check valid/ready stability invariants
        auto cur_req_sig = std::make_tuple(get_bytes_be10(dut.req_session.data()), dut.req_seq, dut.req_count);
        if (prev_req_hold) {
            if (!dut.req_valid || cur_req_sig != prev_req_sig) {
                std::cerr << "FAIL: req_* valid/ready stability violated at cycle " << dut.cycle_cnt << "\n";
                return 1;
            }
        }
        prev_req_hold = (dut.req_valid && !dut.req_ready);
        prev_req_sig = cur_req_sig;

#ifdef TF_MODE_M1
        std::array<uint32_t, 31> cur_bk_sig{};
        std::memcpy(cur_bk_sig.data(), dut.bk_upd.data(), sizeof(cur_bk_sig));
        if (prev_bk_hold && (!dut.bk_valid || cur_bk_sig != prev_bk_sig)) {
            std::cerr << "FAIL: bk_* valid/ready stability violated at cycle " << dut.cycle_cnt << "\n";
            return 1;
        }
        prev_bk_hold = (dut.bk_valid && !dut.bk_ready);
        prev_bk_sig = cur_bk_sig;
#else
        auto cur_tx_sig = std::make_tuple(dut.tx_tdata, dut.tx_tkeep, static_cast<bool>(dut.tx_tlast),
                                          dut.tx_ts, dut.tx_user_ref, dut.tx_seq);
        if (prev_tx_hold && (!dut.tx_valid || cur_tx_sig != prev_tx_sig)) {
            std::cerr << "FAIL: tx_* valid/ready stability violated at cycle " << dut.cycle_cnt << "\n";
            return 1;
        }
        prev_tx_hold = (dut.tx_valid && !dut.tx_ready);
        prev_tx_sig = cur_tx_sig;
#endif

        if (line_rate && line_wait > 0) --line_wait;
        max_fifo_cnt = std::max<uint32_t>(max_fifo_cnt, dut.rx_fifo_count);

        if (dut.rx_valid && dut.rx_ready) {
            ++rx_beats_sent;
            if (line_rate) line_wait = 7;
            const auto& fi = frames[fidx];
            if (!fi.err) {
                for (const auto& [end_off, seq] : fi.msg_ends) {
                    if (end_off >= byte_off && end_off < byte_off + chunk) {
                        rx_last_byte_cyc.try_emplace(seq, dut.cycle_cnt);
                    }
                }
            }
            byte_off += chunk;
            if (last) { byte_off = 0; ++fidx; }
        }

        // Exact MoldUDP64 gap request check (session, seq, count)
        if (dut.req_valid && dut.req_ready) {
            ++req_seen;
            if (exp_reqs.empty()) {
                std::cerr << "FAIL: unexpected RTL gap request seq=" << dut.req_seq
                          << " count=" << dut.req_count << "\n";
                return 1;
            }
            const GapRequest& er = exp_reqs.front();
            auto gs = get_bytes_be10(dut.req_session.data());
            if (gs != er.session || dut.req_seq != er.seq || dut.req_count != er.count) {
                std::cerr << "FAIL gap request mismatch: rtl(seq=" << dut.req_seq << " cnt=" << dut.req_count
                          << ") mod(seq=" << er.seq << " cnt=" << er.count << ")\n";
                return 1;
            }
            exp_reqs.pop_front();
        }

#ifdef TF_MODE_M1
        bool bk_fire = dut.bk_valid && dut.bk_ready;
        const auto& bk_raw = dut.bk_upd;
#else
        bool bk_fire = dut.mon_bk_valid;
        const auto& bk_raw = dut.mon_bk_upd;

        // Run Strategy/Risk/OUCH reference model on exact scheduled evaluation cycles (when !backpressure)
        if (!backpressure && enable_strat) {
            while (!risk_s1_q.empty() && risk_s1_q.front().first <= dut.cycle_cnt &&
                   dut.cycle_cnt >= ouch_next_accept_cyc) {
                OrderReq rr = risk_s1_q.front().second;
                risk_s1_q.pop_front();
                uint8_t rsn = risk_m.check(rr, dut.cycle_cnt);
                if (rsn == 0) {
                    auto bytes = ouch_m.encode(rr);
                    if (bytes) {
                        exp_ouch.push_back({*bytes, rr.seq, ouch_m.stats().last_user_ref});
                        ouch_next_accept_cyc = dut.cycle_cnt + 6;
                    }
                } else {
                    exp_rejs.push_back({rsn, rr.seq, rr.sym_idx});
                }
            }
            while (!strat_s2_q.empty() && strat_s2_q.front().first <= dut.cycle_cnt) {
                BookUpdate su = strat_s2_q.front().second;
                strat_s2_q.pop_front();
                if (auto req = strat_m.evaluate(su, dut.cycle_cnt)) {
                    risk_s1_q.push_back({dut.cycle_cnt + 2, *req});
                }
            }
        }
#endif

        if (bk_fire) {
            uint32_t rtl_rx_ts = 0;
            BookUpdate u = unpack_book_update(bk_raw.data(), rtl_rx_ts);
            if (exp_updates.empty()) {
                std::cerr << "FAIL: unexpected RTL book update seq=" << u.seq
                          << " type=" << u.msg_type << "\n";
                return 1;
            }
            BookUpdate mod = exp_updates.front();
            exp_updates.pop_front();
            check_book_eq(u, mod, bk_seen);
            ++bk_seen;
            if (auto it = rx_last_byte_cyc.find(u.seq); it != rx_last_byte_cyc.end()) {
                bk_lats.push_back(dut.cycle_cnt - it->second);
            }
#ifndef TF_MODE_M1
            if (!backpressure && enable_strat && (u.bbo_changed || scfg.eval_on_any)) {
                strat_s2_q.push_back({dut.cycle_cnt + 2, u});
            }
#endif
            if (!replay_path.empty() && replay_events.size() < max_events_dump && u.msg_type != 'S') {
                std::string sym_clean;
                for (char ch : unpack_symbol(u.stock_symbol)) {
                    if (ch >= 0x20 && ch < 0x7F && ch != '"' && ch != '\\') sym_clean.push_back(ch);
                }
                std::ostringstream js;
                js << "{\"kind\":\"book\",\"cyc\":" << dut.cycle_cnt
                   << ",\"seq\":" << u.seq << ",\"sym\":\"" << sym_clean
                   << "\",\"type\":\"" << u.msg_type << "\",\"bbo_chg\":" << (u.bbo_changed ? 1 : 0)
                   << ",\"bid\":[";
                for (int i = 0; i < 5; ++i) {
                    if (i) js << ",";
                    js << "[" << (u.top.bid[i].valid ? 1 : 0) << "," << u.top.bid[i].price
                       << "," << u.top.bid[i].qty << "," << u.top.bid[i].order_cnt << "]";
                }
                js << "],\"ask\":[";
                for (int i = 0; i < 5; ++i) {
                    if (i) js << ",";
                    js << "[" << (u.top.ask[i].valid ? 1 : 0) << "," << u.top.ask[i].price
                       << "," << u.top.ask[i].qty << "," << u.top.ask[i].order_cnt << "]";
                }
                js << "]}";
                replay_events.push_back(js.str());
            }
        }

#ifndef TF_MODE_M1
        if (dut.rej_valid) {
            ++rej_seen;
            if (!backpressure && enable_strat) {
                if (exp_rejs.empty()) {
                    std::cerr << "FAIL: unexpected RTL risk reject seq=" << dut.rej_seq
                              << " rsn=" << int(dut.rej_reason) << "\n";
                    return 1;
                }
                auto [ersn, eseq, esym] = exp_rejs.front();
                exp_rejs.pop_front();
                if (dut.rej_reason != ersn || dut.rej_seq != eseq || dut.rej_sym != esym) {
                    std::cerr << "FAIL risk reject mismatch: rtl(seq=" << dut.rej_seq << " rsn=" << int(dut.rej_reason)
                              << " sym=" << int(dut.rej_sym) << ") mod(seq=" << eseq << " rsn=" << int(ersn)
                              << " sym=" << int(esym) << ")\n";
                    return 1;
                }
            }
        }

        if (dut.tx_valid && dut.tx_ready) {
            if (!in_ouch_pkt) {
                cur_ouch_first_cyc = dut.cycle_cnt;
                in_ouch_pkt = true;
            }
            uint64_t tw = dut.tx_tdata;
            uint8_t tk = dut.tx_tkeep;
            for (int lane = 0; lane < 8; ++lane) {
                if ((tk >> (7 - lane)) & 1) {
                    cur_ouch.push_back(static_cast<uint8_t>((tw >> (8 * (7 - lane))) & 0xFF));
                }
            }
            if (dut.tx_tlast) {
                if (cur_ouch.size() != kOuchLen) {
                    std::cerr << "FAIL: OUCH 5.0 packet len=" << cur_ouch.size() << "\n";
                    return 1;
                }
                uint64_t seq = dut.tx_seq;
                if (!backpressure && enable_strat) {
                    if (exp_ouch.empty()) {
                        std::cerr << "FAIL: unexpected RTL OUCH order seq=" << seq
                                  << " ref=" << dut.tx_user_ref << "\n";
                        return 1;
                    }
                    auto [eb, eseq, eref] = exp_ouch.front();
                    exp_ouch.pop_front();
                    if (std::memcmp(cur_ouch.data(), eb.data(), kOuchLen) != 0 ||
                        seq != eseq || dut.tx_user_ref != eref) {
                        std::cerr << "FAIL OUCH byte-level mismatch on order #" << ouch_seen
                                  << " seq=" << seq << "/" << eseq << " ref=" << dut.tx_user_ref << "/" << eref << "\n";
                        return 1;
                    }
                }
                uint32_t lf = 0, ll = 0;
                if (auto it = rx_last_byte_cyc.find(seq); it != rx_last_byte_cyc.end()) {
                    lf = cur_ouch_first_cyc - it->second;
                    ll = dut.cycle_cnt - it->second;
                    ouch_lat_first.push_back(lf);
                    ouch_lat_last.push_back(ll);
                }
                if (!replay_path.empty() && replay_events.size() < max_events_dump) {
                    char side = static_cast<char>(cur_ouch[5]);
                    uint32_t qty = (uint32_t(cur_ouch[6]) << 24) | (uint32_t(cur_ouch[7]) << 16) |
                                   (uint32_t(cur_ouch[8]) << 8) | cur_ouch[9];
                    std::string sym(reinterpret_cast<const char*>(&cur_ouch[10]), 8);
                    while (!sym.empty() && sym.back() == ' ') sym.pop_back();
                    uint32_t px = (uint32_t(cur_ouch[22]) << 24) | (uint32_t(cur_ouch[23]) << 16) |
                                  (uint32_t(cur_ouch[24]) << 8) | cur_ouch[25];
                    std::ostringstream js;
                    js << "{\"kind\":\"order\",\"cyc\":" << dut.cycle_cnt
                       << ",\"seq\":" << seq << ",\"ref\":" << dut.tx_user_ref
                       << ",\"sym\":\"" << sym << "\",\"side\":\"" << side
                       << "\",\"qty\":" << qty << ",\"price\":" << px
                       << ",\"lat_first\":" << lf << ",\"lat_last\":" << ll << "}";
                    replay_events.push_back(js.str());
                }
                cur_ouch.clear();
                in_ouch_pkt = false;
                ++ouch_seen;
            }
        }
#endif

        tick(dut);

        if (fidx >= frames.size()) {
            ++drain_cycles;
            bool down_empty = true;
#ifndef TF_MODE_M1
            down_empty = strat_s2_q.empty() && risk_s1_q.empty() && exp_ouch.empty() && exp_rejs.empty();
#endif
            if (exp_updates.empty() && exp_reqs.empty() && down_empty && drain_cycles > 200) break;
            if (drain_cycles > 50000) {
                std::cerr << "FAIL: timed out draining (bk=" << exp_updates.size()
                          << " req=" << exp_reqs.size()
#ifndef TF_MODE_M1
                          << " ouch=" << exp_ouch.size() << " rej=" << exp_rejs.size()
#endif
                          << ")\n";
                return 1;
            }
        }
    }

    auto stats_str = [](std::vector<uint32_t> v) -> std::string {
        if (v.empty()) return "none";
        std::sort(v.begin(), v.end());
        auto pct = [&](double p) { return v[std::min(v.size() - 1, static_cast<size_t>(p * v.size()))]; };
        std::ostringstream os;
        os << "min=" << v.front() << " p50=" << pct(0.50) << " p99=" << pct(0.99) << " max=" << v.back();
        return os.str();
    };

    int errs = 0;
    if (!skip_stats_check) {
        // Eth/UDP
        check_eq_u64("eth_rx_pkt_cnt", dut.eth_rx_pkt_cnt, eth_m.stats().rx_pkt, errs);
        check_eq_u64("eth_udp_pass_cnt", dut.eth_udp_pass_cnt, eth_m.stats().udp_pass, errs);
        check_eq_u64("eth_drop_err_cnt", dut.eth_drop_err_cnt, eth_m.stats().drop_err, errs);
        check_eq_u64("eth_drop_eth_cnt", dut.eth_drop_eth_cnt, eth_m.stats().drop_eth, errs);
        check_eq_u64("eth_drop_ip_cnt", dut.eth_drop_ip_cnt, eth_m.stats().drop_ip, errs);
        check_eq_u64("eth_drop_csum_cnt", dut.eth_drop_csum_cnt, eth_m.stats().drop_csum, errs);
        check_eq_u64("eth_drop_frag_cnt", dut.eth_drop_frag_cnt, eth_m.stats().drop_frag, errs);
        check_eq_u64("eth_drop_udp_cnt", dut.eth_drop_udp_cnt, eth_m.stats().drop_udp, errs);
        check_eq_u64("eth_drop_len_cnt", dut.eth_drop_len_cnt, eth_m.stats().drop_len, errs);
        // MoldUDP64
        check_eq_u64("mold_pkt_cnt", dut.mold_pkt_cnt, mold_m.stats().pkt, errs);
        check_eq_u64("mold_msg_out_cnt", dut.mold_msg_out_cnt, mold_m.stats().msg_out, errs);
        check_eq_u64("mold_hb_cnt", dut.mold_hb_cnt, mold_m.stats().hb, errs);
        check_eq_u64("mold_eos_cnt", dut.mold_eos_cnt, mold_m.stats().eos, errs);
        check_eq_u64("mold_gap_cnt", dut.mold_gap_cnt, mold_m.stats().gap, errs);
        check_eq_u64("mold_dup_pkt_cnt", dut.mold_dup_pkt_cnt, mold_m.stats().dup_pkt, errs);
        check_eq_u64("mold_dup_msg_cnt", dut.mold_dup_msg_cnt, mold_m.stats().dup_msg, errs);
        check_eq_u64("mold_bad_len_cnt", dut.mold_bad_len_cnt, mold_m.stats().bad_len, errs);
        check_eq_u64("mold_truncated_cnt", dut.mold_truncated_cnt, mold_m.stats().truncated, errs);
        check_eq_u64("mold_trailing_byte_cnt", dut.mold_trailing_byte_cnt, mold_m.stats().trailing_byte, errs);
        check_eq_u64("mold_session_err_cnt", dut.mold_session_err_cnt, mold_m.stats().session_err, errs);
        check_eq_u64("mold_malformed_pkt_cnt", dut.mold_malformed_pkt_cnt, mold_m.stats().malformed_pkt, errs);
        check_eq_u64("mold_pkt_err_cnt", dut.mold_pkt_err_cnt, mold_m.stats().pkt_err, errs);
        check_eq_u64("mold_expected_seq", dut.mold_expected_seq, mold_m.stats().expected_seq, errs);
        check_eq_u64("mold_flag_gap_seen", dut.mold_flag_gap_seen, mold_m.stats().flag_gap_seen, errs);
        check_eq_u64("mold_flag_eos_seen", dut.mold_flag_eos_seen, mold_m.stats().flag_eos_seen, errs);
        // Decoder
        check_eq_u64("dec_decoded_cnt", dut.dec_decoded_cnt, dec_m.stats().decoded, errs);
        check_eq_u64("dec_book_msg_cnt", dut.dec_book_msg_cnt, dec_m.stats().book_msg, errs);
        check_eq_u64("dec_nonbook_cnt", dut.dec_nonbook_cnt, dec_m.stats().nonbook, errs);
        check_eq_u64("dec_unknown_type_cnt", dut.dec_unknown_type_cnt, dec_m.stats().unknown_type, errs);
        check_eq_u64("dec_bad_len_cnt", dut.dec_bad_len_cnt, dec_m.stats().bad_len, errs);
        check_eq_u64("dec_bad_field_cnt", dut.dec_bad_field_cnt, dec_m.stats().bad_field, errs);
        // Filter
        check_eq_u64("flt_pass_cnt", dut.flt_pass_cnt, flt_m.stats().pass, errs);
        check_eq_u64("flt_filtered_cnt", dut.flt_filtered_cnt, flt_m.stats().filtered, errs);
        check_eq_u64("flt_dir_bind_cnt", dut.flt_dir_bind_cnt, flt_m.stats().dir_bind, errs);
        check_eq_u64("flt_sym_locate_valid", dut.flt_sym_locate_valid, flt_m.stats().locate_valid, errs);
        check_eq_u64("flt_sym_halted", dut.flt_sym_halted, flt_m.stats().halted, errs);
        check_eq_u64("flt_last_sys_event", dut.flt_last_sys_event, static_cast<uint8_t>(flt_m.stats().last_sys_event), errs);
        // Book
        check_eq_u64("bk_cmd_cnt", dut.bk_cmd_cnt, bk_m.stats().cmd, errs);
        check_eq_u64("bk_live_orders", dut.bk_live_orders, bk_m.stats().live_orders, errs);
        check_eq_u64("bk_peak_orders", dut.bk_peak_orders, bk_m.stats().peak_orders, errs);
        check_eq_u64("bk_collision_cnt", dut.bk_collision_cnt, bk_m.stats().collision, errs);
        check_eq_u64("bk_table_full_cnt", dut.bk_table_full_cnt, bk_m.stats().table_full, errs);
        check_eq_u64("bk_dup_ref_cnt", dut.bk_dup_ref_cnt, bk_m.stats().dup_ref, errs);
        check_eq_u64("bk_order_miss_cnt", dut.bk_order_miss_cnt, bk_m.stats().order_miss, errs);
        check_eq_u64("bk_over_exec_cnt", dut.bk_over_exec_cnt, bk_m.stats().over_exec, errs);
        check_eq_u64("bk_zero_qty_cnt", dut.bk_zero_qty_cnt, bk_m.stats().zero_qty, errs);
        check_eq_u64("bk_sym_mismatch_cnt", dut.bk_sym_mismatch_cnt, bk_m.stats().sym_mismatch, errs);
        check_eq_u64("bk_level_overflow_cnt", dut.bk_level_overflow_cnt, bk_m.stats().level_overflow, errs);
        check_eq_u64("bk_level_evict_cnt", dut.bk_level_evict_cnt, bk_m.stats().level_evict, errs);
        check_eq_u64("bk_level_miss_cnt", dut.bk_level_miss_cnt, bk_m.stats().level_miss, errs);
        check_eq_u64("bk_qty_overflow_cnt", dut.bk_qty_overflow_cnt, bk_m.stats().qty_overflow, errs);
        check_eq_u64("bk_degraded", dut.bk_degraded, bk_m.stats().book_degraded, errs);
        check_eq_u64("bk_last_full_ref", dut.bk_last_full_ref, bk_m.stats().last_full_ref, errs);
        check_eq_u64("bk_flag_table_full", dut.bk_flag_table_full, bk_m.stats().flag_table_full, errs);
        check_eq_u64("bk_flag_dup_ref", dut.bk_flag_dup_ref, bk_m.stats().flag_dup_ref, errs);
        check_eq_u64("bk_flag_order_miss", dut.bk_flag_order_miss, bk_m.stats().flag_order_miss, errs);
        check_eq_u64("bk_flag_over_exec", dut.bk_flag_over_exec, bk_m.stats().flag_over_exec, errs);
        check_eq_u64("bk_flag_sym_mismatch", dut.bk_flag_sym_mismatch, bk_m.stats().flag_sym_mismatch, errs);
        check_eq_u64("bk_flag_level_overflow", dut.bk_flag_level_overflow, bk_m.stats().flag_level_overflow, errs);
#ifndef TF_MODE_M1
        if (!backpressure && enable_strat) {
            check_eq_u64("strat_eval_cnt", dut.strat_eval_cnt, strat_m.stats().eval, errs);
            check_eq_u64("strat_buy_sig_cnt", dut.strat_buy_sig_cnt, strat_m.stats().buy_sig, errs);
            check_eq_u64("strat_sell_sig_cnt", dut.strat_sell_sig_cnt, strat_m.stats().sell_sig, errs);
            check_eq_u64("strat_cooldown_skip_cnt", dut.strat_cooldown_skip_cnt, strat_m.stats().cooldown_skip, errs);
            check_eq_u64("risk_pass_cnt", dut.risk_pass_cnt, risk_m.stats().pass, errs);
            check_eq_u64("risk_reject_cnt", dut.risk_reject_cnt, risk_m.stats().reject, errs);
            check_eq_u64("risk_rej_kill_cnt", dut.risk_rej_kill_cnt, risk_m.stats().rej_kill, errs);
            check_eq_u64("risk_rej_size_cnt", dut.risk_rej_size_cnt, risk_m.stats().rej_size, errs);
            check_eq_u64("risk_rej_pos_cnt", dut.risk_rej_pos_cnt, risk_m.stats().rej_pos, errs);
            check_eq_u64("risk_rej_price_cnt", dut.risk_rej_price_cnt, risk_m.stats().rej_price, errs);
            check_eq_u64("risk_rej_rate_cnt", dut.risk_rej_rate_cnt, risk_m.stats().rej_rate, errs);
            for (int i = 0; i < 8; ++i) {
                int32_t rtl_pos = static_cast<int32_t>(dut.risk_pos[i]);
                if (rtl_pos != risk_m.position(i)) {
                    std::cerr << "  FAIL risk_pos[" << i << "]: rtl=" << rtl_pos << " mod=" << risk_m.position(i) << "\n";
                    ++errs;
                }
            }
            check_eq_u64("ouch_tx_order_cnt", dut.ouch_tx_order_cnt, ouch_m.stats().tx_order, errs);
            check_eq_u64("ouch_last_user_ref", dut.ouch_last_user_ref, ouch_m.stats().last_user_ref, errs);
            check_eq_u64("ouch_flag_ref_exhausted", dut.ouch_flag_ref_exhausted, ouch_m.stats().flag_ref_exhausted, errs);
        }
#endif
        if (errs != 0) {
            std::cerr << "FAIL: " << errs << " counter mismatch(es)\n";
            return 1;
        }
    }

    std::printf("PASS: frames=%zu beats=%u init_cyc=%d bk_updates=%llu reqs=%llu live=%u peak=%u col=%u full=%u "
                "miss=%u lvl_ovf=%u lvl_ev=%u max_fifo=%u\n",
                frames.size(), rx_beats_sent, init_cycles,
                static_cast<unsigned long long>(bk_seen), static_cast<unsigned long long>(req_seen),
                dut.bk_live_orders, dut.bk_peak_orders, dut.bk_collision_cnt,
                dut.bk_table_full_cnt, dut.bk_order_miss_cnt,
                dut.bk_level_overflow_cnt, dut.bk_level_evict_cnt, max_fifo_cnt);
    std::printf("  bk_lat (exact last-byte RX -> bk_valid cycles): %s\n", stats_str(bk_lats).c_str());
#ifndef TF_MODE_M1
    std::printf("  orders=%llu rej=%llu risk_pass=%u risk_rej=%u (kill=%u size=%u pos=%u px=%u rate=%u)\n",
                static_cast<unsigned long long>(ouch_seen), static_cast<unsigned long long>(rej_seen),
                dut.risk_pass_cnt, dut.risk_reject_cnt,
                dut.risk_rej_kill_cnt, dut.risk_rej_size_cnt,
                dut.risk_rej_pos_cnt, dut.risk_rej_price_cnt, dut.risk_rej_rate_cnt);
    std::printf("  order_lat first_beat (exact cycles): %s\n", stats_str(ouch_lat_first).c_str());
    std::printf("  order_lat last_beat  (exact cycles): %s\n", stats_str(ouch_lat_last).c_str());
    std::printf("  dut_internal_lat (caveat rx_ts): first=[%u..%u] last=[%u..%u]\n",
                dut.lat_min_first, dut.lat_max_first, dut.lat_min_last, dut.lat_max_last);
#endif

    if (!replay_path.empty()) {
        std::ostringstream sum;
        sum << "{\"frames\":" << frames.size()
            << ",\"bk_updates\":" << bk_seen
            << ",\"live\":" << dut.bk_live_orders
            << ",\"peak\":" << dut.bk_peak_orders
            << ",\"collisions\":" << dut.bk_collision_cnt
            << ",\"table_full\":" << dut.bk_table_full_cnt
            << ",\"order_miss\":" << dut.bk_order_miss_cnt
            << ",\"max_fifo\":" << max_fifo_cnt
#ifndef TF_MODE_M1
            << ",\"orders\":" << ouch_seen
            << ",\"risk_reject\":" << dut.risk_reject_cnt
#else
            << ",\"orders\":0,\"risk_reject\":0"
#endif
            << ",\"degraded\":" << (dut.bk_degraded ? 1 : 0) << "}";
        write_replay_json(replay_path, symbols, replay_events, ouch_lat_first, ouch_lat_last, sum.str());
    }
    return 0;
}
