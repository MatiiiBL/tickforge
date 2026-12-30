#include "tickforge/eth_udp_parser.hpp"

namespace tickforge {

namespace {

constexpr std::size_t kEthLen = 14;
constexpr std::size_t kUdpHeaderLen = 8;
constexpr std::size_t kMinFrameLen = 42;  // Ethernet + minimal IPv4 + UDP headers

bool ipv4_checksum_ok(Bytes header) {
    std::uint32_t sum = 0;
    for (std::size_t i = 0; i < header.size(); i += 2) {
        sum += static_cast<std::uint32_t>(read_be<2>(header, i));
    }
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    return sum == 0xFFFF;
}

}  // namespace

std::optional<UdpPayload> EthUdpParser::parse(Bytes frame, bool rx_err) {
    ++stats_.rx_pkt;
    const auto drop = [](std::uint64_t& counter) -> std::optional<UdpPayload> {
        ++counter;
        return std::nullopt;
    };

    if (frame.size() < kMinFrameLen) {
        return drop(rx_err ? stats_.drop_err : stats_.drop_len);
    }
    if (read_be<2>(frame, 12) != 0x0800) {
        return drop(stats_.drop_eth);
    }
    const std::size_t ihl_bytes = (frame[kEthLen] & 0x0Fu) * 4u;
    if ((frame[kEthLen] >> 4) != 4 || ihl_bytes < 20) {
        return drop(stats_.drop_ip);
    }
    const std::size_t payload_offset = kEthLen + ihl_bytes + kUdpHeaderLen;
    if (frame.size() < payload_offset) {  // IP options pushed the UDP header past the frame end.
        return drop(rx_err ? stats_.drop_err : stats_.drop_len);
    }
    if (!ipv4_checksum_ok(frame.subspan(kEthLen, ihl_bytes))) {
        return drop(stats_.drop_csum);
    }
    if ((read_be<2>(frame, kEthLen + 6) & 0x3FFF) != 0) {  // MF bit or fragment offset
        return drop(stats_.drop_frag);
    }
    if (frame[kEthLen + 9] != 17) {
        return drop(stats_.drop_udp);
    }
    if (config_.dst_ip && read_be<4>(frame, kEthLen + 16) != *config_.dst_ip) {
        return drop(stats_.drop_ip);
    }
    const std::size_t udp_offset = kEthLen + ihl_bytes;
    if (config_.dst_port && read_be<2>(frame, udp_offset + 2) != *config_.dst_port) {
        return drop(stats_.drop_udp);
    }
    const std::size_t total_len = read_be<2>(frame, kEthLen + 2);
    const std::size_t udp_len = read_be<2>(frame, udp_offset + 4);
    if (udp_len < kUdpHeaderLen || total_len != ihl_bytes + udp_len) {
        return drop(stats_.drop_len);
    }

    const std::size_t payload_len = udp_len - kUdpHeaderLen;
    const std::size_t available = frame.size() - payload_offset;
    const bool truncated = available < payload_len;
    if (truncated || rx_err) {
        ++(rx_err ? stats_.drop_err : stats_.drop_len);
        const std::size_t streamed = truncated ? available : payload_len;
        if (streamed == 0) {
            return std::nullopt;
        }
        return UdpPayload{frame.subspan(payload_offset, streamed), true};
    }
    ++stats_.udp_pass;
    if (payload_len == 0) {  // No beats to stream, so the MoldUDP64 stage never sees this packet.
        return std::nullopt;
    }
    return UdpPayload{frame.subspan(payload_offset, payload_len), false};
}

}  // namespace tickforge
