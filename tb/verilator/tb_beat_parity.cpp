// Beat-level error parity test: tf_eth_udp_parser + tf_moldudp64_parser vs. C++20 parse_beats().
// Covers odd/even IPv4 IHL 5..15, single/multi-beat rx_tuser_err, ST_HOLD padding errors, ST_DRAIN
// errors, truncation + error, bad_len + error, back-to-back errored frames, and req_ready drops.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

#include "Vtb_beat_parity.h"
#include "tickforge/eth_udp_parser.hpp"
#include "tickforge/moldudp64_parser.hpp"
#include "verilated.h"

using namespace tickforge;

namespace {

void put_be(std::vector<uint8_t>& buf, size_t off, uint64_t val, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        buf[off + i] = static_cast<uint8_t>((val >> (8 * (n - 1 - i))) & 0xFF);
    }
}

uint16_t get_be16(const std::vector<uint8_t>& buf, size_t off) {
    return static_cast<uint16_t>((buf[off] << 8) | buf[off + 1]);
}

void fix_csum(std::vector<uint8_t>& frame) {
    size_t ihl = (frame[14] & 0x0Fu) * 4u;
    put_be(frame, 24, 0, 2);
    uint32_t sum = 0;
    for (size_t i = 0; i < ihl; i += 2) sum += get_be16(frame, 14 + i);
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    put_be(frame, 24, ~sum & 0xFFFF, 2);
}

std::vector<uint8_t> make_frame(const std::vector<uint8_t>& payload, size_t opt_bytes, size_t pad_bytes = 0) {
    std::vector<uint8_t> f(14 + 20 + opt_bytes + 8, 0);
    put_be(f, 12, 0x0800, 2);
    f[14] = static_cast<uint8_t>(0x45 + opt_bytes / 4);
    put_be(f, 16, 28 + opt_bytes + payload.size(), 2);
    f[22] = 64;
    f[23] = 17;
    put_be(f, 26, 0xC0000201, 4);
    put_be(f, 30, 0xE9FC0001, 4);
    put_be(f, 34 + opt_bytes, 30000, 2);
    put_be(f, 36 + opt_bytes, 26400, 2);
    put_be(f, 38 + opt_bytes, 8 + payload.size(), 2);
    fix_csum(f);
    f.insert(f.end(), payload.begin(), payload.end());
    f.insert(f.end(), pad_bytes, 0xAA);
    return f;
}

std::vector<uint8_t> make_mold(uint64_t seq, const std::vector<std::vector<uint8_t>>& msgs,
                               int count_override = -1, size_t trail = 0) {
    std::vector<uint8_t> p(20, 0);
    std::memcpy(p.data(), "SESSION001", 10);
    put_be(p, 10, seq, 8);
    uint16_t cnt = count_override >= 0 ? static_cast<uint16_t>(count_override) : static_cast<uint16_t>(msgs.size());
    put_be(p, 18, cnt, 2);
    for (const auto& m : msgs) {
        size_t o = p.size();
        p.resize(o + 2 + m.size());
        put_be(p, o, m.size(), 2);
        std::copy(m.begin(), m.end(), p.begin() + static_cast<ptrdiff_t>(o + 2));
    }
    p.insert(p.end(), trail, 0xEE);
    return p;
}

struct FrameCase {
    std::vector<uint8_t> frame;
    std::vector<uint8_t> beat_err;
};

struct RtlResult {
    std::vector<uint8_t> udp_bytes;
    std::vector<uint8_t> udp_beat_err;
    std::vector<std::pair<uint64_t, std::vector<uint8_t>>> msgs;
    uint32_t eth_pass = 0, eth_drop_err = 0, eth_drop_len = 0, eth_drop_csum = 0;
    uint32_t mold_pkt = 0, mold_pkt_err = 0, mold_malformed = 0, mold_trunc = 0, mold_trail = 0;
    uint32_t mold_bad_len = 0, mold_hb = 0, mold_msg_out = 0, mold_req_drop = 0;
    uint64_t mold_exp_seq = 0;
};

RtlResult run_rtl_seq(const std::vector<FrameCase>& cases, bool req_ready_val = true) {
    Vtb_beat_parity dut;
    RtlResult r;
    dut.clk = 0;
    dut.rst = 1;
    dut.rx_valid = 0;
    dut.rx_tdata = 0;
    dut.rx_tkeep = 0;
    dut.rx_tlast = 0;
    dut.rx_tuser_err = 0;
    dut.rx_ts = 0;
    dut.raw_ready = 1;
    dut.req_ready = req_ready_val ? 1 : 0;

    std::vector<uint8_t> cur;
    auto tick = [&]() {
        dut.clk = 0;
        dut.eval();
        if (!dut.rst && dut.obs_udp_valid && dut.obs_udp_ready) {
            uint64_t d = dut.obs_udp_tdata;
            uint8_t k = dut.obs_udp_tkeep;
            for (int i = 0; i < 8; ++i) {
                if ((k >> (7 - i)) & 1) {
                    r.udp_bytes.push_back(static_cast<uint8_t>((d >> (8 * (7 - i))) & 0xFF));
                }
            }
            r.udp_beat_err.push_back(dut.obs_udp_tuser_err ? 1 : 0);
        }
        if (dut.rst) {
            cur.clear();
        } else if (dut.raw_valid && dut.raw_ready) {
            uint64_t d = dut.raw_tdata;
            uint8_t k = dut.raw_tkeep;
            for (int i = 0; i < 8; ++i) {
                if ((k >> (7 - i)) & 1) cur.push_back(static_cast<uint8_t>((d >> (8 * (7 - i))) & 0xFF));
            }
            if (dut.raw_tlast) {
                r.msgs.emplace_back(dut.raw_seq, cur);
                cur.clear();
            }
        }
        dut.clk = 1;
        dut.eval();
    };

    for (int i = 0; i < 4; ++i) tick();
    dut.rst = 0;
    uint32_t ts = 1;
    for (const auto& fc : cases) {
        size_t n_beats = (fc.frame.size() + 7) / 8;
        for (size_t b = 0; b < n_beats; ++b) {
            uint64_t word = 0;
            uint8_t keep = 0;
            for (size_t i = 0; i < 8; ++i) {
                size_t idx = b * 8 + i;
                if (idx < fc.frame.size()) {
                    word |= uint64_t(fc.frame[idx]) << (8 * (7 - i));
                    keep |= uint8_t(1u << (7 - i));
                }
            }
            dut.rx_valid = 1;
            dut.rx_tdata = word;
            dut.rx_tkeep = keep;
            dut.rx_tlast = (b + 1 == n_beats) ? 1 : 0;
            dut.rx_tuser_err = (b < fc.beat_err.size() && fc.beat_err[b]) ? 1 : 0;
            dut.rx_ts = ts++;
            while (true) {
                dut.eval();
                bool take = dut.rx_ready;
                tick();
                if (take) break;
            }
        }
    }
    dut.rx_valid = 0;
    dut.rx_tlast = 0;
    dut.rx_tuser_err = 0;
    for (int i = 0; i < 64; ++i) tick();

    r.eth_pass = dut.eth_udp_pass;
    r.eth_drop_err = dut.eth_drop_err;
    r.eth_drop_len = dut.eth_drop_len;
    r.eth_drop_csum = dut.eth_drop_csum;
    r.mold_pkt = dut.mold_pkt;
    r.mold_pkt_err = dut.mold_pkt_err;
    r.mold_malformed = dut.mold_malformed_pkt;
    r.mold_trunc = dut.mold_truncated;
    r.mold_trail = dut.mold_trailing_byte;
    r.mold_bad_len = dut.mold_bad_len;
    r.mold_hb = dut.mold_hb;
    r.mold_msg_out = dut.mold_msg_out;
    r.mold_req_drop = dut.mold_req_drop;
    r.mold_exp_seq = dut.mold_expected_seq;
    return r;
}

std::vector<uint8_t> synth_msg(char t, size_t len, uint8_t seed) {
    std::vector<uint8_t> m(len, seed);
    m[0] = static_cast<uint8_t>(t);
    return m;
}

int g_checks = 0;
int g_fails = 0;

void check_seq(const char* name, const std::vector<FrameCase>& cases, bool req_ready_val = true) {
    ++g_checks;
    RtlResult rtl = run_rtl_seq(cases, req_ready_val);
    EthUdpParser eth({.dst_ip = std::nullopt, .dst_port = std::nullopt});
    MoldUdp64Parser mold({});
    std::vector<uint8_t> m_udp, m_berr;
    std::vector<std::pair<uint64_t, std::vector<uint8_t>>> m_msgs;
    for (const auto& fc : cases) {
        auto udp = eth.parse_beats(fc.frame, fc.beat_err);
        if (!udp) continue;
        m_udp.insert(m_udp.end(), udp->data.begin(), udp->data.end());
        if (udp->beat_err.empty()) {
            m_berr.insert(m_berr.end(), (udp->data.size() + 7) / 8, 0);
        } else {
            m_berr.insert(m_berr.end(), udp->beat_err.begin(), udp->beat_err.end());
        }
        auto res = mold.parse_beats(udp->data, udp->beat_err);
        for (const auto& msg : res.messages) {
            m_msgs.emplace_back(msg.seq, std::vector<uint8_t>(msg.data.begin(), msg.data.end()));
        }
    }
    bool ok = true;
    auto eq = [&](const char* fld, uint64_t a, uint64_t b) {
        if (a != b) {
            std::printf("FAIL %s: %s rtl=%llu model=%llu\n", name, fld,
                        static_cast<unsigned long long>(a), static_cast<unsigned long long>(b));
            ok = false;
        }
    };
    if (rtl.udp_bytes != m_udp || rtl.udp_beat_err != m_berr || rtl.msgs != m_msgs) {
        std::printf("FAIL %s: stream mismatch (udp %zu/%zu, msgs %zu/%zu)\n", name,
                    rtl.udp_bytes.size(), m_udp.size(), rtl.msgs.size(), m_msgs.size());
        ok = false;
    }
    eq("eth_pass", rtl.eth_pass, eth.stats().udp_pass);
    eq("eth_drop_err", rtl.eth_drop_err, eth.stats().drop_err);
    eq("eth_drop_len", rtl.eth_drop_len, eth.stats().drop_len);
    eq("eth_drop_csum", rtl.eth_drop_csum, eth.stats().drop_csum);
    eq("mold_pkt", rtl.mold_pkt, mold.stats().pkt);
    eq("mold_pkt_err", rtl.mold_pkt_err, mold.stats().pkt_err);
    eq("mold_malformed", rtl.mold_malformed, mold.stats().malformed_pkt);
    eq("mold_trunc", rtl.mold_trunc, mold.stats().truncated);
    eq("mold_trail", rtl.mold_trail, mold.stats().trailing_byte);
    eq("mold_bad_len", rtl.mold_bad_len, mold.stats().bad_len);
    eq("mold_hb", rtl.mold_hb, mold.stats().hb);
    eq("mold_msg_out", rtl.mold_msg_out, mold.stats().msg_out);
    eq("mold_exp_seq", rtl.mold_exp_seq, mold.stats().expected_seq);
    if (!ok) ++g_fails;
}

}  // namespace

int main() {
    auto m1 = synth_msg('D', 19, 0x11);
    auto m2 = synth_msg('A', 36, 0x22);
    auto m3 = synth_msg('S', 12, 0x33);

    // 1. All IHL values 5..15 (odd and even), single and multi-beat errors, and padding.
    for (size_t ihl = 5; ihl <= 15; ++ihl) {
        size_t opt = (ihl - 5) * 4;
        auto frame = make_frame(make_mold(1, {m1, m2, m3}), opt, (ihl & 1) ? 0 : 7);
        size_t n_beats = (frame.size() + 7) / 8;
        for (size_t b = 0; b < n_beats; ++b) {
            std::vector<uint8_t> err(n_beats, 0);
            err[b] = 1;
            check_seq("ihl_single", {{frame, err}});
        }
        // Multi-beat errors (6+7, 1+5)
        std::vector<uint8_t> e67(n_beats, 0), e15(n_beats, 0);
        if (n_beats > 7) { e67[6] = 1; e67[7] = 1; check_seq("ihl_multi_67", {{frame, e67}}); }
        if (n_beats > 5) { e15[1] = 1; e15[5] = 1; check_seq("ihl_multi_15", {{frame, e15}}); }
    }

    // 2. Truncated frame with rx_tuser_err on final beat.
    for (size_t cut : {size_t{1}, size_t{7}, size_t{20}, size_t{35}}) {
        auto frame = make_frame(make_mold(1, {m1, m2}), 0, 0);
        frame.resize(frame.size() - cut);
        std::vector<uint8_t> err((frame.size() + 7) / 8, 0);
        err.back() = 1;
        check_seq("trunc_err", {{frame, err}});
    }

    // 3. ST_DRAIN (bad IPv4 checksum) + mid-payload error.
    {
        auto bad = make_frame(make_mold(1, {m1}), 0, 0);
        bad[25] ^= 1;
        std::vector<uint8_t> err((bad.size() + 7) / 8, 0);
        err[6] = 1;
        check_seq("st_drain_err", {{bad, err}});
    }

    // 4. bad_len block followed by errored later beat.
    {
        std::vector<uint8_t> bad_blk(51, 'I');
        auto frame = make_frame(make_mold(1, {m1, bad_blk, m3}), 0, 0);
        size_t n_beats = (frame.size() + 7) / 8;
        std::vector<uint8_t> err(n_beats, 0);
        err[n_beats - 1] = 1;
        check_seq("bad_len_then_err", {{frame, err}});
    }

    // 5. Back-to-back errored frames immediately followed by a clean frame (no idle).
    {
        auto f1 = make_frame(make_mold(1, {m1, m2}), 0, 0);
        auto f2 = make_frame(make_mold(3, {m1, m3}), 4, 0);
        auto f3 = make_frame(make_mold(5, {m3}), 0, 0);
        std::vector<uint8_t> e1((f1.size() + 7) / 8, 0), e2((f2.size() + 7) / 8, 0);
        e1[6] = 1;
        e2[8] = 1;
        check_seq("b2b_err_then_clean", {{f1, e1}, {f2, e2}, {f3, {}}});
    }

    // 6. ST_HOLD padding error and trailing-byte suppression.
    {
        auto f = make_frame(make_mold(1, {m1}, -1, 10), 0, 0);
        std::vector<uint8_t> err((f.size() + 7) / 8, 0);
        err.back() = 1;
        check_seq("trail_err", {{f, err}});
    }

    // 7. req_ready = 0 backpressure on 5 consecutive gap packets -> exactly 4 drops.
    {
        std::vector<FrameCase> gaps;
        for (int i = 0; i < 5; ++i) {
            gaps.push_back({make_frame(make_mold(10ULL * static_cast<uint64_t>(i + 1), {m3}), 0, 0), {}});
        }
        RtlResult rtl = run_rtl_seq(gaps, false);
        ++g_checks;
        if (rtl.mold_req_drop != 4) {
            std::printf("FAIL req_drop: got %u expected 4\n", rtl.mold_req_drop);
            ++g_fails;
        }
    }

    if (g_fails) {
        std::printf("FAIL tb_beat_parity: %d/%d passed (%d failed)\n", g_checks - g_fails, g_checks, g_fails);
        return 1;
    }
    std::printf("PASS tb_beat_parity: %d/%d cases matched RTL (IHL 5..15, multi-beat, ST_DRAIN, bad_len, b2b, req_drop)\n",
                g_checks, g_checks);
    return 0;
}
