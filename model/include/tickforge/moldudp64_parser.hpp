// MoldUDP64 V1.00 downstream parser. Mirrors tf_moldudp64_parser (docs/architecture.md 4.4).
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "tickforge/types.hpp"

namespace tickforge {

using Session = std::array<std::uint8_t, 10>;

struct RawMsg {
    std::uint64_t seq = 0;
    Bytes data;  // Points into the payload passed to parse().
};

// Fields of the 20-byte MoldUDP64 Request Packet.
struct GapRequest {
    Session session{};
    std::uint64_t seq = 0;
    std::uint16_t count = 0;  // Saturates at 0xFFFF.
    std::array<std::uint8_t, 20> encode() const;
};

class MoldUdp64Parser {
public:
    struct Config {
        std::optional<Session> session;  // set = cfg_session_lock_en; unset latches the first session
        std::uint64_t seq_init = 1;
        bool drop_on_gap = false;
    };

    // stat_req_drop_cnt is tracked at the Engine/CLI level via Engine::on_gap_request().
    struct Stats {
        std::uint64_t pkt = 0;
        std::uint64_t msg_out = 0;
        std::uint64_t hb = 0;
        std::uint64_t eos = 0;
        std::uint64_t gap = 0;
        std::uint64_t dup_pkt = 0;
        std::uint64_t dup_msg = 0;
        std::uint64_t bad_len = 0;
        std::uint64_t truncated = 0;
        std::uint64_t trailing_byte = 0;
        std::uint64_t session_err = 0;
        std::uint64_t malformed_pkt = 0;
        std::uint64_t pkt_err = 0;
        std::uint64_t expected_seq = 1;
        bool flag_gap_seen = false;
        bool flag_eos_seen = false;

        template <class F>
        void visit(F&& f) const {
            f("stat_pkt_cnt", pkt);
            f("stat_msg_out_cnt", msg_out);
            f("stat_hb_cnt", hb);
            f("stat_eos_cnt", eos);
            f("stat_gap_cnt", gap);
            f("stat_dup_pkt_cnt", dup_pkt);
            f("stat_dup_msg_cnt", dup_msg);
            f("stat_bad_len_cnt", bad_len);
            f("stat_truncated_cnt", truncated);
            f("stat_trailing_byte_cnt", trailing_byte);
            f("stat_session_err_cnt", session_err);
            f("stat_malformed_pkt_cnt", malformed_pkt);
            f("stat_pkt_err_cnt", pkt_err);
            f("expected_seq", expected_seq);
            f("flag_gap_seen", std::uint64_t{flag_gap_seen});
            f("flag_eos_seen", std::uint64_t{flag_eos_seen});
        }
    };

    struct Result {
        std::vector<RawMsg> messages;
        std::optional<GapRequest> request;
    };

    explicit MoldUdp64Parser(const Config& config);

    // Parses one UDP payload. Legacy frame-level `udp_err` delivers complete blocks.
    Result parse(Bytes payload, bool udp_err = false);

    // Beat-accurate overload matching tf_moldudp64_parser: udp_beat_err[b] != 0 marks 64-bit UDP
    // payload beat b (bytes [8*b .. 8*b+7]) as carrying udp_tuser_err = 1. Every byte of an errored
    // beat and any later beat is unusable; messages completed strictly before that beat are kept,
    // while a damaged header (< 20 usable bytes) drops the entire packet with stat_pkt_err_cnt only.
    Result parse_beats(Bytes payload, std::span<const std::uint8_t> udp_beat_err);

    const Stats& stats() const { return stats_; }

private:
    Result parse_impl(Bytes payload, std::size_t usable_len, bool udp_err);

    Config config_;
    std::optional<Session> session_;
    Stats stats_;
};

}  // namespace tickforge
