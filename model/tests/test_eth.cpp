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
