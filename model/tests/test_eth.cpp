#include "test_util.hpp"
#include "tickforge/eth_udp_parser.hpp"

using namespace tickforge;
using namespace test;

namespace {

void fix_checksum(ByteVec& frame) {
    const std::size_t ihl = (frame[14] & 0x0Fu) * 4u;
    put_be<2>(frame, 24, 0);
    std::uint32_t sum = 0;
    for (std::size_t i = 0; i < ihl; i += 2) sum += static_cast<std::uint32_t>(read_be<2>(frame, 14 + i));
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    put_be<2>(frame, 24, ~sum & 0xFFFF);
}

ByteVec frame_of(const ByteVec& payload, std::size_t option_bytes = 0) {
    ByteVec frame(14 + 20 + option_bytes + 8);
    put_be<2>(frame, 12, 0x0800);
    frame[14] = static_cast<std::uint8_t>(0x45 + option_bytes / 4);
    put_be<2>(frame, 16, 28 + option_bytes + payload.size());
    frame[22] = 1;
    frame[23] = 17;
    put_be<4>(frame, 26, 0xC000'0201);
    put_be<4>(frame, 30, 0xE9FC'0001);
    put_be<2>(frame, 34 + option_bytes, 30000);
    put_be<2>(frame, 36 + option_bytes, 26400);
    put_be<2>(frame, 38 + option_bytes, 8 + payload.size());
    fix_checksum(frame);
    frame.insert(frame.end(), payload.begin(), payload.end());
    return frame;
}

const ByteVec kPayload{1, 2, 3, 4, 5};

}  // namespace

TEST(eth, passes_payload_and_strips_padding) {
    EthUdpParser parser({.dst_ip = 0xE9FC'0001, .dst_port = std::uint16_t{26400}});
    ByteVec frame = frame_of(kPayload);
    frame.resize(60);
    const auto udp = parser.parse(frame);
    CHECK(udp && !udp->err);
    CHECK(udp && ByteVec(udp->data.begin(), udp->data.end()) == kPayload);
    CHECK_EQ(parser.stats().udp_pass, 1u);
    CHECK(!parser.parse(frame_of({})));  // An empty datagram has no beats to stream.
    CHECK_EQ(parser.stats().udp_pass, 2u);
}

TEST(eth, accepts_ipv4_options) {
    EthUdpParser parser({});
    const ByteVec frame = frame_of(kPayload, 40);  // The payload points into the frame.
    const auto udp = parser.parse(frame);
    CHECK(udp && ByteVec(udp->data.begin(), udp->data.end()) == kPayload);
}

TEST(eth, drop_reasons) {
    EthUdpParser parser({.dst_ip = 0xE9FC'0001, .dst_port = std::uint16_t{26400}});
    const auto dropped = [&](ByteVec frame, bool fix = true) {
        if (fix) fix_checksum(frame);
        return !parser.parse(frame).has_value();
    };
    const ByteVec good = frame_of(kPayload);

    ByteVec frame = good;
    put_be<2>(frame, 12, 0x86DD);
    CHECK(dropped(frame));
    CHECK_EQ(parser.stats().drop_eth, 1u);

    frame = good;
    frame[14] = 0x65;  // version 6
    CHECK(dropped(frame));
    frame = good;
    frame[14] = 0x44;  // IHL 4
    CHECK(dropped(frame));
    frame = good;
    put_be<4>(frame, 30, 0x0A00'0001);  // other destination
    CHECK(dropped(frame));
    CHECK_EQ(parser.stats().drop_ip, 3u);

    frame = good;
    frame[25] ^= 1;
    CHECK(dropped(frame, false));
    CHECK_EQ(parser.stats().drop_csum, 1u);

    frame = good;
    put_be<2>(frame, 20, 0x2000);  // more fragments
    CHECK(dropped(frame));
    frame = good;
    put_be<2>(frame, 20, 0x0001);  // fragment offset
    CHECK(dropped(frame));
    CHECK_EQ(parser.stats().drop_frag, 2u);

    frame = good;
    frame[23] = 6;  // TCP
    CHECK(dropped(frame));
    frame = good;
    put_be<2>(frame, 36, 26401);
    CHECK(dropped(frame));
    CHECK_EQ(parser.stats().drop_udp, 2u);

    CHECK(dropped(ByteVec(good.begin(), good.begin() + 41), false));  // runt
    frame = good;
    put_be<2>(frame, 38, 7);  // UDP length below its own header
    CHECK(dropped(frame));
    frame = good;
    put_be<2>(frame, 16, 32);  // total_len shorter than IHL + udp_len
    CHECK(dropped(frame));
    CHECK_EQ(parser.stats().drop_len, 3u);

    frame = good;
    put_be<2>(frame, 16, 35);  // IPv4 total_len larger than IHL + udp_len (trailing IP padding) is accepted
    CHECK(!dropped(frame));

    frame = good;
    put_be<2>(frame, 20, 0x4000);  // Don't Fragment is fine
    CHECK(!dropped(frame));

    const auto& s = parser.stats();
    CHECK_EQ(s.rx_pkt, s.udp_pass + s.drop_err + s.drop_eth + s.drop_ip + s.drop_csum + s.drop_frag + s.drop_udp +
                           s.drop_len);
}

TEST(eth, truncated_frame_streams_partial_payload_with_error) {
    EthUdpParser parser({});
    ByteVec frame = frame_of(kPayload);
    frame.resize(frame.size() - 2);
    const auto udp = parser.parse(frame);
    CHECK(udp && udp->err && udp->data.size() == 3);
    CHECK_EQ(parser.stats().drop_len, 1u);

    const ByteVec whole = frame_of(kPayload);
    const auto flagged = parser.parse(whole, true);
    CHECK(flagged && flagged->err && flagged->data.size() == 5);
    CHECK_EQ(parser.stats().drop_err, 1u);
    CHECK_EQ(parser.stats().udp_pass, 0u);
}

TEST(eth, parse_beats_odd_and_even_ihl_errors) {
    // Odd IHL (5 words, 42 B header): hdr_last_beat = 5, room = 6, sh = 2.
    ByteVec odd_pay(24);
    for (std::size_t i = 0; i < odd_pay.size(); ++i) odd_pay[i] = static_cast<std::uint8_t>(0x10 + i);
    ByteVec odd_frame = frame_of(odd_pay, 0);  // 66 B (9 beats: 0..8)
    {
        EthUdpParser parser({});
        std::vector<std::uint8_t> err(9, 0);
        err[3] = 1;  // Header error before hdr_last_beat: emits only room=6 bytes from beat 5.
        const auto udp = parser.parse_beats(odd_frame, err);
        CHECK(udp && udp->err && udp->data.size() == 6);
        CHECK(udp && udp->beat_err == (std::vector<std::uint8_t>{1}));
        CHECK_EQ(parser.stats().drop_err, 1u);
    }
    {
        EthUdpParser parser({});
        std::vector<std::uint8_t> err(9, 0);
        err[6] = 1;  // Mid-payload beat 6 keeps 6 carried + sh=2 bytes = 8 B.
        const auto udp = parser.parse_beats(odd_frame, err);
        CHECK(udp && udp->err && udp->data.size() == 8);
        CHECK(udp && udp->beat_err == (std::vector<std::uint8_t>{1}));
    }
    {
        EthUdpParser parser({});
        std::vector<std::uint8_t> err(9, 0);
        err[7] = 1;  // Beat 7 completes word 1: 16 B streamed, beat 1 flagged.
        const auto udp = parser.parse_beats(odd_frame, err);
        CHECK(udp && udp->err && udp->data.size() == 16);
        CHECK(udp && udp->beat_err == (std::vector<std::uint8_t>{0, 1}));
    }
    {
        // Trailing Ethernet padding error (ST_HOLD): final buffered word is marked err.
        ByteVec padded = frame_of(ByteVec{1, 2, 3, 4, 5, 6, 7, 8, 9}, 0);  // 51 B -> padded to 60 B (8 beats)
        padded.resize(60, 0);
        EthUdpParser parser({});
        std::vector<std::uint8_t> err(8, 0);
        err[7] = 1;  // Bytes 56..59 are padding after byte 50.
        const auto udp = parser.parse_beats(padded, err);
        CHECK(udp && udp->err && udp->data.size() == 9);
        CHECK(udp && udp->beat_err == (std::vector<std::uint8_t>{0, 1}));
    }

    // Even IHL (6 words, 46 B header): hdr_last_beat = 5, room = 2, sh = 6.
    ByteVec even_frame = frame_of(odd_pay, 4);  // 70 B (9 beats: 0..8)
    {
        EthUdpParser parser({});
        std::vector<std::uint8_t> err(9, 0);
        err[5] = 1;  // Header beat 5 emits room=2 bytes.
        const auto udp = parser.parse_beats(even_frame, err);
        CHECK(udp && udp->err && udp->data.size() == 2);
        CHECK(udp && udp->beat_err == (std::vector<std::uint8_t>{1}));
    }
    {
        EthUdpParser parser({});
        std::vector<std::uint8_t> err(9, 0);
        err[6] = 1;  // Beat 6 emits 2 carried + sh=6 = 8 B.
        const auto udp = parser.parse_beats(even_frame, err);
        CHECK(udp && udp->err && udp->data.size() == 8);
        CHECK(udp && udp->beat_err == (std::vector<std::uint8_t>{1}));
    }
    {
        // Truncation without rx_tuser_err flags drop_len and marks final output beat err.
        ByteVec trunc = frame_of(odd_pay, 0);
        trunc.resize(55);
        EthUdpParser parser({});
        const auto udp = parser.parse_beats(trunc, {});
        CHECK(udp && udp->err && udp->data.size() == 13);
        CHECK(udp && udp->beat_err == (std::vector<std::uint8_t>{0, 1}));
        CHECK_EQ(parser.stats().drop_len, 1u);
    }
    {
        // Header checksum failure still wins over rx_tuser_err, matching tf_eth_udp_parser.
        ByteVec bad = odd_frame;
        bad[25] ^= 1;
        EthUdpParser parser({});
        std::vector<std::uint8_t> err(9, 0);
        err[6] = 1;
        CHECK(!parser.parse_beats(bad, err).has_value());
        CHECK_EQ(parser.stats().drop_csum, 1u);
        CHECK_EQ(parser.stats().drop_err, 0u);
    }
    {
        // Out-of-frame beat_err index is ignored.
        EthUdpParser parser({});
        std::vector<std::uint8_t> err(12, 0);
        err[10] = 1;
        const auto udp = parser.parse_beats(odd_frame, err);
        CHECK(udp && !udp->err && udp->beat_err.empty() && udp->data.size() == odd_pay.size());
        CHECK_EQ(parser.stats().udp_pass, 1u);
    }
    {
        // Zero-byte errored frame counts as drop_err (matching tf_eth_udp_parser), not drop_len.
        EthUdpParser parser({});
        CHECK(!parser.parse_beats({}, std::vector<std::uint8_t>{1}).has_value());
        CHECK_EQ(parser.stats().drop_err, 1u);
        CHECK_EQ(parser.stats().drop_len, 0u);
    }
}
