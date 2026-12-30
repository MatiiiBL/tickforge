// Differential Verilator test for WP D:
//   tf_strategy, tf_risk_check, tf_ouch_encoder vs C++20 reference model (libtickforge.a).
// Tests:
//   1. Randomized end-to-end stream of book updates through strat -> risk -> ouch with
//      random backpressure on ord_ready/pass_ready/tx_ready, kill switch pulses, cooldowns,
//      halted/degraded books, and all 5 risk rejection reasons.
//   2. Exact 47-byte OUCH 5.0 Enter Order byte-for-byte parity.
//   3. Direct tf_risk_check corner cases: qty=0, qty=999999 vs 1000000, price=0,
//      price=1999999900 vs 1999999901, signed symmetric pos [-max_pos, +max_pos],
//      max_orders_per_win=0, rate_window wraparound past 2^32, kill_switch beats kill_clear.
//   4. Direct tf_ouch_encoder exhaustion: cannot verify 2^32 iterations fast, so we test
//      back-to-back orders, TIF='0' and '3', and hex uppercase ClOrdID formatting.
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iostream>
#include <random>
#include <vector>

#include "Vtf_ouch_encoder.h"
#include "Vtf_risk_check.h"
#include "Vtf_strategy.h"
#include "verilated.h"

#include "tickforge/strategy_risk_ouch.hpp"

namespace {

using namespace tickforge;

void set_u64_arr_word(VlWide<11>& w, int bit_off, uint64_t val, int bits) {
    for (int b = 0; b < bits; ++b) {
        int dst = bit_off + b;
        int wi = dst / 32;
        int bi = dst % 32;
        if ((val >> b) & 1ULL) w[wi] |= (1U << bi);
        else                   w[wi] &= ~(1U << bi);
    }
}

void set_bits(uint32_t* words, int bit_off, uint64_t val, int bits) {
    for (int b = 0; b < bits; ++b) {
        int dst = bit_off + b;
        int wi = dst / 32;
        int bi = dst % 32;
        if ((val >> b) & 1ULL) words[wi] |= (1U << bi);
        else                   words[wi] &= ~(1U << bi);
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

// Bit offsets in tf_book_update_t (LSB-first packed SV struct, reversed from declaration order).
// Declaration order (MSB -> LSB):
//   sym_idx[3], stock_symbol[64], sym_halted[1], seq[64], rx_ts[32], msg_type[8],
//   bbo_changed[1], top5_changed[1], book_degraded[1],
//   bid_valid[5], bid_price[5*32=160], bid_qty[160], bid_cnt[5*16=80],
//   ask_valid[5], ask_price[160], ask_qty[160], ask_cnt[80]
void pack_book_update(uint32_t* dst, int nwords, const BookUpdate& u, uint32_t rx_ts) {
    std::memset(dst, 0, sizeof(uint32_t) * nwords);
    int off = 0;
    for (int i = 0; i < 5; ++i) {
        set_bits(dst, off, u.top.ask[i].order_cnt, 16); off += 16;
    }
    for (int i = 0; i < 5; ++i) {
        set_bits(dst, off, u.top.ask[i].qty, 32); off += 32;
    }
    for (int i = 0; i < 5; ++i) {
        set_bits(dst, off, u.top.ask[i].price, 32); off += 32;
    }
    for (int i = 0; i < 5; ++i) {
        set_bits(dst, off, u.top.ask[i].valid ? 1 : 0, 1); off += 1;
    }
    for (int i = 0; i < 5; ++i) {
        set_bits(dst, off, u.top.bid[i].order_cnt, 16); off += 16;
    }
    for (int i = 0; i < 5; ++i) {
        set_bits(dst, off, u.top.bid[i].qty, 32); off += 32;
    }
    for (int i = 0; i < 5; ++i) {
        set_bits(dst, off, u.top.bid[i].price, 32); off += 32;
    }
    for (int i = 0; i < 5; ++i) {
        set_bits(dst, off, u.top.bid[i].valid ? 1 : 0, 1); off += 1;
    }
    set_bits(dst, off, u.book_degraded ? 1 : 0, 1); off += 1;
    set_bits(dst, off, u.top5_changed ? 1 : 0, 1); off += 1;
    set_bits(dst, off, u.bbo_changed ? 1 : 0, 1); off += 1;
    set_bits(dst, off, static_cast<uint8_t>(u.msg_type), 8); off += 8;
    set_bits(dst, off, rx_ts, 32); off += 32;
    set_bits(dst, off, u.seq, 64); off += 64;
    set_bits(dst, off, u.sym_halted ? 1 : 0, 1); off += 1;
    set_bits(dst, off, u.stock_symbol, 64); off += 64;
    set_bits(dst, off, u.sym_idx, 3); off += 3;
    if (off != 985) {
        std::cerr << "INTERNAL ERROR: tf_book_update_t width mismatch: " << off << "\n";
        std::exit(2);
    }
}

// tf_order_req_t: sym_idx[3], stock_symbol[64], side[1], qty[32], price[32], seq[64], rx_ts[32] = 228 bits
void pack_order_req(uint32_t* dst, int nwords, const OrderReq& r, uint32_t rx_ts) {
    std::memset(dst, 0, sizeof(uint32_t) * nwords);
    int off = 0;
    set_bits(dst, off, rx_ts, 32); off += 32;
    set_bits(dst, off, r.seq, 64); off += 64;
    set_bits(dst, off, r.price, 32); off += 32;
    set_bits(dst, off, r.qty, 32); off += 32;
    set_bits(dst, off, r.side == Side::Sell ? 1 : 0, 1); off += 1;
    set_bits(dst, off, r.stock_symbol, 64); off += 64;
    set_bits(dst, off, r.sym_idx, 3); off += 3;
    if (off != 228) {
        std::cerr << "INTERNAL ERROR: tf_order_req_t width mismatch: " << off << "\n";
        std::exit(2);
    }
}

OrderReq unpack_order_req(const uint32_t* src, uint32_t& rx_ts) {
    OrderReq r;
    int off = 0;
    rx_ts = static_cast<uint32_t>(get_bits(src, off, 32)); off += 32;
    r.seq = get_bits(src, off, 64); off += 64;
    r.price = static_cast<uint32_t>(get_bits(src, off, 32)); off += 32;
    r.qty = static_cast<uint32_t>(get_bits(src, off, 32)); off += 32;
    r.side = get_bits(src, off, 1) ? Side::Sell : Side::Buy; off += 1;
    r.stock_symbol = get_bits(src, off, 64); off += 64;
    r.sym_idx = static_cast<uint8_t>(get_bits(src, off, 3)); off += 3;
    return r;
}

template <class Top>
void tick(Top& top) {
    top.clk = 0;
    top.eval();
    top.clk = 1;
    top.eval();
}

void test_strategy_diff() {
    std::mt19937_64 rng(0x574A7E61ULL);
    Vtf_strategy dut;
    Strategy::Config cfg;
    cfg.enabled = true;
    cfg.halt_on_degraded = true;
    cfg.eval_on_any = false;
    cfg.edge_only = true;
    cfg.aggressive = true;
    cfg.imb_num = 1;
    cfg.imb_den = 3;
    cfg.min_depth = 500;
    cfg.max_spread = 500;
    cfg.order_qty = 100;
    cfg.cooldown_cycles = 25;
    Strategy model(cfg);

    dut.rst = 1;
    dut.cycle_cnt = 0;
    dut.cfg_strat_en = cfg.enabled;
    dut.cfg_halt_on_degraded = cfg.halt_on_degraded;
    dut.cfg_eval_on_any = cfg.eval_on_any;
    dut.cfg_edge_only = cfg.edge_only;
    dut.cfg_aggressive = cfg.aggressive;
    dut.cfg_imb_num = cfg.imb_num;
    dut.cfg_imb_den = cfg.imb_den;
    dut.cfg_min_depth = cfg.min_depth;
    dut.cfg_max_spread = cfg.max_spread;
    dut.cfg_order_qty = cfg.order_qty;
    dut.cfg_cooldown_cycles = cfg.cooldown_cycles;
    dut.bk_valid = 0;
    dut.ord_ready = 1;
    tick(dut);
    tick(dut);
    dut.rst = 0;

    std::deque<std::pair<OrderReq, uint32_t>> expected;
    std::deque<std::pair<BookUpdate, uint32_t>> s1_pipe; // tracks update entering S1 -> evaluated in S2
    bool s1_occ = false, s2_occ = false;
    BookUpdate s1_u{}, s2_u{};
    uint32_t s1_ts = 0, s2_ts = 0;

    uint32_t cycle = 0;
    int sent = 0, got = 0;
    const std::array<uint64_t, 8> syms = {
        pack_symbol("AAPL"), pack_symbol("MSFT"), pack_symbol("NVDA"), pack_symbol("AMZN"),
        pack_symbol("GOOGL"), pack_symbol("META"), pack_symbol("TSLA"), pack_symbol("AMD")
    };

    for (int step = 0; step < 30000; ++step) {
        dut.cycle_cnt = cycle;
        // Random valid/ready backpressure
        dut.ord_ready = (rng() % 5 != 0);
        bool drive = (sent < 15000) && (rng() % 3 != 0);
        BookUpdate u{};
        uint32_t rx_ts = static_cast<uint32_t>(cycle);
        if (drive) {
            u.sym_idx = static_cast<uint8_t>(rng() % 8);
            u.stock_symbol = syms[u.sym_idx];
            u.sym_halted = (rng() % 20 == 0);
            u.book_degraded = (rng() % 30 == 0);
            u.bbo_changed = (rng() % 5 != 0);
            u.seq = static_cast<uint64_t>(sent + 1);
            u.msg_type = 'A';
            uint32_t bid_px = 1000000U + static_cast<uint32_t>(rng() % 100) * 100U;
            uint32_t spread = static_cast<uint32_t>(rng() % 8) * 100U; // includes locked/crossed
            if (rng() % 15 == 0) spread = 0;
            u.top.bid[0] = {rng() % 20 != 0, bid_px, static_cast<uint32_t>(rng() % 2000), 1};
            u.top.ask[0] = {rng() % 20 != 0, (rng() % 25 == 0 && bid_px > 100) ? bid_px - 100 : bid_px + spread,
                            static_cast<uint32_t>(rng() % 2000), 1};
            pack_book_update(dut.bk_upd.data(), 31, u, rx_ts);
            dut.bk_valid = 1;
        } else {
            dut.bk_valid = 0;
        }

        // Pre-edge checks / compute handshakes (3-stage pipeline: S1 -> S2 -> S3 -> ord_req)
        dut.eval();
        bool s3_ready_pre = !dut.ord_valid || dut.ord_ready;
        bool s2_ready_pre = !s2_occ || s3_ready_pre;
        bool s1_ready_pre = !s1_occ || s2_ready_pre;
        bool bk_fire = dut.bk_valid && dut.bk_ready;
        bool ord_fire = dut.ord_valid && dut.ord_ready;

        if (ord_fire) {
            if (expected.empty()) {
                std::cerr << "FAIL strat: unexpected RTL order at cycle " << cycle << "\n";
                std::exit(1);
            }
            uint32_t got_ts = 0;
            OrderReq got_r = unpack_order_req(dut.ord_req.data(), got_ts);
            auto [exp_r, exp_ts] = expected.front();
            expected.pop_front();
            if (got_r.sym_idx != exp_r.sym_idx || got_r.stock_symbol != exp_r.stock_symbol ||
                got_r.side != exp_r.side || got_r.qty != exp_r.qty || got_r.price != exp_r.price ||
                got_r.seq != exp_r.seq || got_ts != exp_ts) {
                std::cerr << "FAIL strat: mismatch seq=" << got_r.seq << " exp_seq=" << exp_r.seq
                          << " px=" << got_r.price << " exp_px=" << exp_r.price
                          << " side=" << int(got_r.side) << " exp_side=" << int(exp_r.side) << "\n";
                std::exit(1);
            }
            ++got;
        }

        // Model mirrors Stage 3 evaluation cycle exactly.
        if (s2_occ && s3_ready_pre) {
            if (auto r = model.evaluate(s2_u, cycle)) {
                expected.push_back({*r, s2_ts});
            }
            s2_occ = false;
        }
        if (s1_occ && s2_ready_pre) {
            s2_occ = true;
            s2_u = s1_u;
            s2_ts = s1_ts;
            s1_occ = false;
        }
        if (bk_fire && s1_ready_pre) {
            ++sent;
            if (cfg.enabled && (u.bbo_changed || cfg.eval_on_any)) {
                s1_occ = true;
                s1_u = u;
                s1_ts = rx_ts;
            }
        }

        tick(dut);
        ++cycle;
    }

    if (!expected.empty() || dut.stat_buy_sig_cnt != model.stats().buy_sig ||
        dut.stat_sell_sig_cnt != model.stats().sell_sig ||
        dut.stat_cooldown_skip_cnt != model.stats().cooldown_skip ||
        dut.stat_eval_cnt != model.stats().eval) {
        std::cerr << "FAIL strat stats: rtl(eval=" << dut.stat_eval_cnt
                  << " buy=" << dut.stat_buy_sig_cnt << " sell=" << dut.stat_sell_sig_cnt
                  << " cd=" << dut.stat_cooldown_skip_cnt << ") model(eval=" << model.stats().eval
                  << " buy=" << model.stats().buy_sig << " sell=" << model.stats().sell_sig
                  << " cd=" << model.stats().cooldown_skip << ") rem=" << expected.size() << "\n";
        std::exit(1);
    }
    std::printf("PASS tf_strategy diff: %d updates, %d orders emitted, %llu cd_skip\n",
                sent, got, static_cast<unsigned long long>(model.stats().cooldown_skip));
}

void test_risk_diff() {
    std::mt19937_64 rng(0x1234ABCDULL);
    Vtf_risk_check dut;
    RiskCheck::Config cfg;
    cfg.max_order_qty = 500;
    cfg.max_pos = 1200;
    cfg.price_min.fill(10000);
    cfg.price_max.fill(2000000);
    cfg.rate_en = true;
    cfg.max_orders_per_win = 4;
    cfg.rate_window_cycles = 30;
    RiskCheck model(cfg);

    dut.rst = 1;
    dut.cycle_cnt = 0;
    dut.cfg_kill_switch = 0;
    dut.cfg_kill_clear = 0;
    dut.cfg_max_order_qty = cfg.max_order_qty;
    dut.cfg_max_pos = cfg.max_pos;
    for (int i = 0; i < 8; ++i) {
        dut.cfg_price_min[i] = cfg.price_min[i];
        dut.cfg_price_max[i] = cfg.price_max[i];
    }
    dut.cfg_rate_en = cfg.rate_en;
    dut.cfg_max_orders_per_win = cfg.max_orders_per_win;
    dut.cfg_rate_window_cycles = cfg.rate_window_cycles;
    dut.ord_valid = 0;
    dut.pass_ready = 1;
    tick(dut);
    tick(dut);
    dut.rst = 0;

    bool s1_occ = false;
    OrderReq s1_r{};
    uint32_t s1_ts = 0;
    std::deque<std::pair<OrderReq, uint32_t>> expected_pass;
    std::deque<std::tuple<uint8_t, uint64_t, uint8_t>> expected_rej;

    // Start near 2^32 wraparound to verify rate-window wrap safety!
    uint32_t cycle = 0xFFFF'FF00U;
    uint64_t model_cycle = 0xFFFF'FF00ULL;
    int sent = 0;

    for (int step = 0; step < 25000; ++step) {
        dut.cycle_cnt = cycle;
        // Occasional kill switch & clear pulses (including simultaneous kill+clear!)
        bool ks = (step % 400 == 120) || (step % 400 == 121);
        bool kc = (step % 400 == 121) || (step % 400 == 135);
        dut.cfg_kill_switch = ks;
        dut.cfg_kill_clear = kc;
        dut.pass_ready = (rng() % 4 != 0);

        OrderReq r{};
        uint32_t rx_ts = cycle;
        bool drive = (sent < 12000) && (rng() % 2 == 0);
        if (drive) {
            r.sym_idx = static_cast<uint8_t>(rng() % 8);
            r.stock_symbol = pack_symbol("AAPL");
            r.side = (rng() % 2) ? Side::Sell : Side::Buy;
            int qm = static_cast<int>(rng() % 10);
            if (qm == 0) r.qty = 0;
            else if (qm == 1) r.qty = cfg.max_order_qty + 1;
            else if (qm == 2) r.qty = 1000000;
            else r.qty = static_cast<uint32_t>(1 + (rng() % 500));

            int pm = static_cast<int>(rng() % 10);
            if (pm == 0) r.price = 0;
            else if (pm == 1) r.price = cfg.price_min[0] - 1;
            else if (pm == 2) r.price = cfg.price_max[0] + 1;
            else if (pm == 3) r.price = kOuchMaxPrice + 1;
            else r.price = 10000U + static_cast<uint32_t>(rng() % 1990000U);

            r.seq = static_cast<uint64_t>(sent + 1);
            pack_order_req(dut.ord_req.data(), 8, r, rx_ts);
            dut.ord_valid = 1;
        } else {
            dut.ord_valid = 0;
        }

        dut.eval();
        bool s2_ready_pre = !dut.pass_valid || dut.pass_ready;
        bool ord_fire = dut.ord_valid && dut.ord_ready;
        bool pass_fire = dut.pass_valid && dut.pass_ready;

        if (pass_fire) {
            uint32_t got_ts = 0;
            OrderReq got = unpack_order_req(dut.pass_req.data(), got_ts);
            auto [exp, exp_ts] = expected_pass.front();
            expected_pass.pop_front();
            if (got.seq != exp.seq || got.qty != exp.qty || got.price != exp.price || got_ts != exp_ts) {
                std::cerr << "FAIL risk pass mismatch seq=" << got.seq << " exp=" << exp.seq << "\n";
                std::exit(1);
            }
        }
        if (dut.rej_valid) {
            auto [exp_rsn, exp_seq, exp_sym] = expected_rej.front();
            expected_rej.pop_front();
            if (dut.rej_reason != exp_rsn || dut.rej_seq != exp_seq || dut.rej_sym != exp_sym) {
                std::cerr << "FAIL risk rej mismatch seq=" << dut.rej_seq << " exp=" << exp_seq
                          << " rsn=" << int(dut.rej_reason) << " exp=" << int(exp_rsn) << "\n";
                std::exit(1);
            }
        }

        // Model mirrors S2 atomically with live ks/kc!
        model.set_kill_switch(ks);
        if (s1_occ && s2_ready_pre) {
            uint8_t rsn = model.check(s1_r, model_cycle);
            if (rsn == 0) expected_pass.push_back({s1_r, s1_ts});
            else          expected_rej.push_back({rsn, s1_r.seq, s1_r.sym_idx});
            s1_occ = false;
        }
        if (!ks && kc) model.clear_kill();
        if (ord_fire && !s1_occ) {
            ++sent;
            s1_occ = true;
            s1_r = r;
            s1_ts = rx_ts;
        }

        tick(dut);
        ++cycle;
        ++model_cycle;
    }

    if (!expected_pass.empty() || !expected_rej.empty() ||
        dut.stat_pass_cnt != model.stats().pass ||
        dut.stat_reject_cnt != model.stats().reject ||
        dut.stat_rej_kill_cnt != model.stats().rej_kill ||
        dut.stat_rej_size_cnt != model.stats().rej_size ||
        dut.stat_rej_pos_cnt != model.stats().rej_pos ||
        dut.stat_rej_price_cnt != model.stats().rej_price ||
        dut.stat_rej_rate_cnt != model.stats().rej_rate) {
        std::cerr << "FAIL risk stats mismatch! rtl pass=" << dut.stat_pass_cnt
                  << " model=" << model.stats().pass
                  << " rej rtl=" << dut.stat_reject_cnt << " model=" << model.stats().reject << "\n";
        std::exit(1);
    }
    for (int i = 0; i < 8; ++i) {
        int32_t rtl_pos = static_cast<int32_t>(dut.pos[i]);
        if (rtl_pos != model.position(i)) {
            std::cerr << "FAIL risk pos[" << i << "] rtl=" << rtl_pos << " model=" << model.position(i) << "\n";
            std::exit(1);
        }
        if (std::abs(static_cast<int64_t>(rtl_pos)) > cfg.max_pos) {
            std::cerr << "FAIL risk pos out of bounds!\n";
            std::exit(1);
        }
    }
    std::printf("PASS tf_risk_check diff (2^32 wrap): %d orders, %llu pass, %llu rej "
                "(kill=%llu size=%llu pos=%llu px=%llu rate=%llu)\n",
                sent,
                static_cast<unsigned long long>(model.stats().pass),
                static_cast<unsigned long long>(model.stats().reject),
                static_cast<unsigned long long>(model.stats().rej_kill),
                static_cast<unsigned long long>(model.stats().rej_size),
                static_cast<unsigned long long>(model.stats().rej_pos),
                static_cast<unsigned long long>(model.stats().rej_price),
                static_cast<unsigned long long>(model.stats().rej_rate));
}

void test_ouch_diff() {
    std::mt19937_64 rng(0x00C450ULL);
    for (char tif : {'0', '3'}) {
        Vtf_ouch_encoder dut;
        OuchEncoder model(tif, 1);

        dut.rst = 1;
        dut.cfg_tif = static_cast<uint8_t>(tif);
        dut.pass_valid = 0;
        dut.tx_ready = 1;
        tick(dut);
        tick(dut);
        dut.rst = 0;

        std::vector<uint8_t> cur;
        std::deque<std::pair<OuchBytes, uint32_t>> expected;
        int sent = 0, recv = 0;

        for (int step = 0; step < 5000; ++step) {
            dut.tx_ready = (rng() % 4 != 0);
            OrderReq r{};
            uint32_t rx_ts = static_cast<uint32_t>(step * 3);
            bool drive = (sent < 250) && (rng() % 2 == 0);
            if (drive) {
                r.sym_idx = static_cast<uint8_t>(rng() % 8);
                r.stock_symbol = (r.sym_idx & 1) ? pack_symbol("GOOGL") : pack_symbol("AAPL");
                r.side = (rng() % 2) ? Side::Sell : Side::Buy;
                r.qty = static_cast<uint32_t>(1 + (rng() % 999999));
                r.price = static_cast<uint32_t>(1 + (rng() % kOuchMaxPrice));
                r.seq = static_cast<uint64_t>(sent + 1);
                pack_order_req(dut.pass_req.data(), 8, r, rx_ts);
                dut.pass_valid = 1;
            } else {
                dut.pass_valid = 0;
            }

            dut.eval();
            bool accept = dut.pass_valid && dut.pass_ready;
            bool tx_fire = dut.tx_valid && dut.tx_ready;

            if (tx_fire) {
                uint64_t w = dut.tx_tdata;
                uint8_t k = dut.tx_tkeep;
                for (int lane = 0; lane < 8; ++lane) {
                    if ((k >> (7 - lane)) & 1) {
                        cur.push_back(static_cast<uint8_t>((w >> (8 * (7 - lane))) & 0xFF));
                    }
                }
                if (dut.tx_tlast) {
                    if (expected.empty()) {
                        std::cerr << "FAIL ouch: unexpected packet\n";
                        std::exit(1);
                    }
                    auto [exp_b, exp_ts] = expected.front();
                    expected.pop_front();
                    if (cur.size() != kOuchLen || std::memcmp(cur.data(), exp_b.data(), kOuchLen) != 0 ||
                        dut.tx_ts != exp_ts) {
                        std::cerr << "FAIL ouch: byte mismatch tif='" << tif << "' order " << recv << "\n";
                        std::exit(1);
                    }
                    cur.clear();
                    ++recv;
                }
            }
            if (accept) {
                auto b = model.encode(r);
                if (!b) {
                    std::cerr << "FAIL ouch model exhausted unexpectedly\n";
                    std::exit(1);
                }
                expected.push_back({*b, rx_ts});
                ++sent;
            }
            tick(dut);
        }

        if (!expected.empty() || recv != sent || dut.stat_tx_order_cnt != model.stats().tx_order ||
            dut.last_user_ref != model.stats().last_user_ref) {
            std::cerr << "FAIL ouch count: sent=" << sent << " recv=" << recv << "\n";
            std::exit(1);
        }
    }
    std::printf("PASS tf_ouch_encoder diff: 500 orders (TIF='0' & '3'), persistent encoder, byte-identical 47 B OUCH 5.0\n");
}

void test_risk_directed_corners() {
    Vtf_risk_check dut;
    auto reset_dut = [&](uint32_t max_qty, uint32_t max_pos, uint32_t px_max, bool rate_en,
                         uint8_t max_per_win, uint32_t win) {
        dut.rst = 1; dut.cycle_cnt = 100;
        dut.cfg_kill_switch = 0; dut.cfg_kill_clear = 0;
        dut.cfg_max_order_qty = max_qty; dut.cfg_max_pos = max_pos;
        for (int i = 0; i < 8; ++i) { dut.cfg_price_min[i] = 0; dut.cfg_price_max[i] = px_max; }
        dut.cfg_rate_en = rate_en; dut.cfg_max_orders_per_win = max_per_win;
        dut.cfg_rate_window_cycles = win;
        dut.ord_valid = 0; dut.pass_ready = 1;
        tick(dut); tick(dut); dut.rst = 0;
    };
    auto send_one = [&](uint8_t sym, bool sell, uint32_t qty, uint32_t px) -> std::pair<bool, uint8_t> {
        OrderReq r{sym, pack_symbol("AAPL"), sell ? Side::Sell : Side::Buy, qty, px, 1};
        pack_order_req(dut.ord_req.data(), 8, r, dut.cycle_cnt);
        dut.ord_valid = 1;
        tick(dut);
        dut.ord_valid = 0;
        tick(dut);
        return {dut.pass_valid != 0, dut.rej_valid ? dut.rej_reason : uint8_t{0}};
    };
    auto must = [&](bool ok, const char* msg) {
        if (!ok) { std::cerr << "FAIL directed risk: " << msg << "\n"; std::exit(1); }
    };

    // OUCH max qty boundary (999,999 vs 1,000,000) and OUCH max price boundary (1,999,999,900 vs +1)
    reset_dut(0xFFFFFFFFU, 0x80000000U, 0xFFFFFFFFU, false, 16, 100);
    auto [p1, r1] = send_one(0, false, 999999, 1999999900);
    must(p1 && r1 == 0, "OUCH exact max qty/px should pass");
    auto [p2, r2] = send_one(1, false, 1000000, 1000);
    must(!p2 && (r2 & kRejSize), "qty 1,000,000 must reject REJ_SIZE");
    auto [p3, r3] = send_one(2, false, 1, 1999999901);
    must(!p3 && (r3 & kRejPrice), "price 1,999,999,901 must reject REJ_PRICE");

    // cfg_rate_en=1 with cfg_rate_window_cycles=0 must fail closed
    reset_dut(1000, 10000, 1000000, true, 16, 0);
    auto [p4, r4] = send_one(0, false, 10, 1000);
    must(!p4 && (r4 & kRejRate), "rate_en=1 & window=0 must fail closed");

    // cfg_max_orders_per_win=0 must reject all orders
    reset_dut(1000, 10000, 1000000, true, 0, 100);
    auto [p5, r5] = send_one(0, false, 10, 1000);
    must(!p5 && (r5 & kRejRate), "max_orders_per_win=0 must reject REJ_RATE");

    // cfg_rate_en=0 retains NEWEST 16 timestamps when re-enabled (no stale-oldest leak!)
    reset_dut(1000, 100000, 1000000, false, 16, 500);
    for (int i = 0; i < 20; ++i) {
        dut.cycle_cnt = 100 + i;
        auto [pi, ri] = send_one(0, false, 1, 1000);
        must(pi && ri == 0, "rate_en=0 burst must pass");
    }
    dut.cfg_rate_en = 1;
    dut.cycle_cnt = 150; // All 16 newest timestamps (112..157 range) are still within 500 cycles!
    auto [p6, r6] = send_one(0, false, 1, 1000);
    must(!p6 && (r6 & kRejRate), "re-enabling rate_en after 20 orders must block on newest 16");

    // cfg_max_pos[31]=1 clamps to INT32_MAX rather than wrapping negative
    reset_dut(999999, 0x80000000U, 1000000, false, 16, 100);
    auto [p7, r7] = send_one(0, false, 100, 1000);
    must(p7 && r7 == 0, "cfg_max_pos=0x80000000 must clamp safely to INT32_MAX");

    std::printf("PASS tf_risk_check directed corners (OUCH bounds, fail-closed win=0, max=0, newest-16, pos clamp)\n");
}

void test_strategy_directed_modes() {
    Vtf_strategy dut;
    auto reset_strat = [&](bool en, bool halt_deg, bool eval_any, bool edge_only, bool aggr) {
        dut.rst = 1; dut.cycle_cnt = 0;
        dut.cfg_strat_en = en; dut.cfg_halt_on_degraded = halt_deg;
        dut.cfg_eval_on_any = eval_any; dut.cfg_edge_only = edge_only;
        dut.cfg_aggressive = aggr;
        dut.cfg_imb_num = 1; dut.cfg_imb_den = 2;
        dut.cfg_min_depth = 100; dut.cfg_max_spread = 500;
        dut.cfg_order_qty = 50; dut.cfg_cooldown_cycles = 0;
        dut.bk_valid = 0; dut.ord_ready = 1;
        tick(dut); tick(dut); dut.rst = 0;
    };
    auto send_u = [&](bool bbo_chg, bool deg, uint32_t bid_px, uint32_t ask_px,
                      uint32_t bid_q, uint32_t ask_q) -> std::pair<bool, uint32_t> {
        BookUpdate u{};
        u.sym_idx = 0; u.stock_symbol = pack_symbol("AAPL"); u.bbo_changed = bbo_chg;
        u.book_degraded = deg;
        u.top.bid[0] = {true, bid_px, bid_q, 1};
        u.top.ask[0] = {true, ask_px, ask_q, 1};
        pack_book_update(dut.bk_upd.data(), 31, u, 1);
        dut.bk_valid = 1; tick(dut); dut.bk_valid = 0;
        tick(dut); tick(dut);
        uint32_t ts = 0;
        OrderReq r = unpack_order_req(dut.ord_req.data(), ts);
        return {dut.ord_valid != 0, r.price};
    };
    auto must = [&](bool ok, const char* msg) {
        if (!ok) { std::cerr << "FAIL directed strat: " << msg << "\n"; std::exit(1); }
    };

    reset_strat(false, true, false, true, true);
    must(!send_u(true, false, 1000, 1100, 500, 100).first, "strat_en=0 must emit nothing");

    reset_strat(true, false, true, false, false);
    auto [s1, px1] = send_u(false, true, 1000, 1100, 500, 100);
    must(s1 && px1 == 1000, "eval_any+!halt_deg+passive must emit at bid price");
    auto [s2, px2] = send_u(false, true, 1000, 1100, 500, 100);
    must(s2 && px2 == 1000, "edge_only=0 must re-fire on repeat signal");

    std::printf("PASS tf_strategy directed modes (en=0, eval_any, !halt_deg, !edge_only, passive px)\n");
}

}  // namespace

int main(int argc, char** argv) {
    Verilated::commandArgs(argc, argv);
    test_strategy_diff();
    test_risk_diff();
    test_ouch_diff();
    test_risk_directed_corners();
    test_strategy_directed_modes();
    return 0;
}
