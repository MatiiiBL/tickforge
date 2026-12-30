#include "tickforge/moldudp64_parser.hpp"

#include <algorithm>

namespace tickforge {

namespace {

constexpr std::size_t kHeaderLen = 20;
constexpr std::uint16_t kEndOfSession = 0xFFFF;

}  // namespace

std::array<std::uint8_t, 20> GapRequest::encode() const {
    std::array<std::uint8_t, 20> out{};
    std::copy(session.begin(), session.end(), out.begin());
    write_be<8>(out, 10, seq);
    write_be<2>(out, 18, count);
    return out;
}

MoldUdp64Parser::MoldUdp64Parser(const Config& config) : config_(config), session_(config.session) {
    stats_.expected_seq = config.seq_init;
}

MoldUdp64Parser::Result MoldUdp64Parser::parse(Bytes payload, bool udp_err) {
    return parse_impl(payload, payload.size(), udp_err);
}

MoldUdp64Parser::Result MoldUdp64Parser::parse_beats(Bytes payload, std::span<const std::uint8_t> udp_beat_err) {
    const std::size_t n_beats = (payload.size() + 7) / 8;
    const std::size_t limit = std::min(n_beats, udp_beat_err.size());
    for (std::size_t b = 0; b < limit; ++b) {
        if (udp_beat_err[b] != 0) {
            return parse_impl(payload, std::min(payload.size(), b * 8), true);
        }
    }
    return parse_impl(payload, payload.size(), false);
}

MoldUdp64Parser::Result MoldUdp64Parser::parse_impl(Bytes payload, std::size_t usable_len, bool udp_err) {
    Result result;
    ++stats_.pkt;
    if (udp_err) {
        ++stats_.pkt_err;
    }
    const Bytes view = payload.subspan(0, usable_len);
    if (view.size() < kHeaderLen) {
        if (!udp_err) {
            ++stats_.malformed_pkt;
        }
        return result;
    }

    Session session{};
    std::copy_n(view.begin(), session.size(), session.begin());
    if (!session_) {
        session_ = session;
    }
    if (session != *session_) {
        ++stats_.session_err;
        return result;
    }

    const std::uint64_t pkt_seq = read_be<8>(view, 10);
    const std::uint16_t msg_count = static_cast<std::uint16_t>(read_be<2>(view, 18));
    std::uint64_t block_count = msg_count;
    if (msg_count == 0) {
        ++stats_.hb;
    } else if (msg_count == kEndOfSession) {
        ++stats_.eos;
        stats_.flag_eos_seen = true;
        block_count = 0;
    }

    std::uint64_t skip = 0;  // Leading blocks already delivered by an earlier packet.
    if (pkt_seq > stats_.expected_seq) {
        const std::uint64_t missing = pkt_seq - stats_.expected_seq;
        ++stats_.gap;
        stats_.flag_gap_seen = true;
        result.request = GapRequest{session, stats_.expected_seq,
                                    static_cast<std::uint16_t>(std::min<std::uint64_t>(missing, 0xFFFF))};
        if (config_.drop_on_gap) {
            return result;
        }
        stats_.expected_seq = pkt_seq;
    } else if (block_count != 0) {
        const std::uint64_t already_seen = stats_.expected_seq - pkt_seq;
        if (already_seen >= block_count) {
            ++stats_.dup_pkt;
            stats_.dup_msg += block_count;
            return result;
        }
        skip = already_seen;
    }

    std::size_t offset = kHeaderLen;
    for (std::uint64_t i = 0; i < block_count; ++i) {
        const std::size_t remaining = view.size() - offset;
        const std::size_t len = remaining >= 2 ? read_be<2>(view, offset) : 0;
        if (remaining >= 2 && (len == 0 || len > kMaxItchLen)) {
            ++stats_.bad_len;
            return result;
        }
        if (remaining < 2 + len) {  // Also covers a cut-off length field or errored trailing beat.
            if (!udp_err) {  // An errored packet is already accounted for by pkt_err.
                ++stats_.truncated;
            }
            return result;
        }
        if (i < skip) {
            ++stats_.dup_msg;
        } else {
            result.messages.push_back({pkt_seq + i, view.subspan(offset + 2, len)});
            ++stats_.msg_out;
            ++stats_.expected_seq;
        }
        offset += 2 + len;
    }
    if (!udp_err) {
        stats_.trailing_byte += payload.size() - offset;
    }
    return result;
}

}  // namespace tickforge
