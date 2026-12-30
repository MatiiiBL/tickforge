#include "tickforge/eth_udp_parser.hpp"

#include <algorithm>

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

std::vector<std::uint8_t> final_beat_err(std::size_t streamed) {
    std::vector<std::uint8_t> err((streamed + 7) / 8, 0);
    if (!err.empty()) {
        err.back() = 1;
    }
    return err;
}

}  // namespace

std::optional<UdpPayload> EthUdpParser::parse(Bytes frame, bool rx_err) {
    if (!rx_err) {
        return parse_beats(frame, {});
    }
    ++stats_.rx_pkt;
    const auto drop = [](std::uint64_t& counter) -> std::optional<UdpPayload> {
        ++counter;
        return std::nullopt;
    };
    if (frame.size() < kMinFrameLen) {
        return drop(stats_.drop_err);
    }
    if (read_be<2>(frame, 12) != 0x0800) {
        return drop(stats_.drop_eth);
    }
    const std::size_t ihl_bytes = (frame[kEthLen] & 0x0Fu) * 4u;
    if ((frame[kEthLen] >> 4) != 4 || ihl_bytes < 20) {
        return drop(stats_.drop_ip);
    }
    const std::size_t payload_offset = kEthLen + ihl_bytes + kUdpHeaderLen;
    if (frame.size() < payload_offset) {
        return drop(stats_.drop_err);
    }
    if (!ipv4_checksum_ok(frame.subspan(kEthLen, ihl_bytes))) {
        return drop(stats_.drop_csum);
    }
    if ((read_be<2>(frame, kEthLen + 6) & 0x3FFF) != 0) {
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
    if (udp_len < kUdpHeaderLen || total_len < ihl_bytes + udp_len) {
        return drop(stats_.drop_len);
    }
    ++stats_.drop_err;
    const std::size_t streamed = std::min(udp_len - kUdpHeaderLen, frame.size() - payload_offset);
    if (streamed == 0) {
        return std::nullopt;
    }
    return UdpPayload{frame.subspan(payload_offset, streamed), true, {}};
}

std::optional<UdpPayload> EthUdpParser::parse_beats(Bytes frame, std::span<const std::uint8_t> rx_beat_err) {
    ++stats_.rx_pkt;
    const auto drop = [](std::uint64_t& counter) -> std::optional<UdpPayload> {
        ++counter;
        return std::nullopt;
    };
    const auto find_first_err = [&](std::size_t max_beats) -> std::optional<std::size_t> {
        const std::size_t limit = std::min(max_beats, rx_beat_err.size());
        for (std::size_t b = 0; b < limit; ++b) {
            if (rx_beat_err[b] != 0) {
                return b;
            }
        }
        return std::nullopt;
    };

    const std::size_t n_beats = (frame.size() + 7) / 8;
    const auto first_err = find_first_err(std::max<std::size_t>(1, n_beats));

    if (frame.size() < kMinFrameLen) {
        return drop(first_err ? stats_.drop_err : stats_.drop_len);
    }
    if (read_be<2>(frame, 12) != 0x0800) {
        return drop(stats_.drop_eth);
    }
    const std::size_t ihl_words = frame[kEthLen] & 0x0Fu;
    const std::size_t ihl_bytes = ihl_words * 4u;
    if ((frame[kEthLen] >> 4) != 4 || ihl_bytes < 20) {
        return drop(stats_.drop_ip);
    }
    const std::size_t payload_offset = kEthLen + ihl_bytes + kUdpHeaderLen;
    if (frame.size() < payload_offset) {  // IP options pushed the UDP header past the frame end.
        return drop(first_err ? stats_.drop_err : stats_.drop_len);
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
    if (udp_len < kUdpHeaderLen || total_len < ihl_bytes + udp_len) {
        return drop(stats_.drop_len);
    }

    const std::size_t payload_len = udp_len - kUdpHeaderLen;
    const std::size_t available = frame.size() - payload_offset;
    const bool truncated = available < payload_len;

    // tf_eth_udp_parser alignment: odd IHL starts payload at lane 2 (sh=2, room=6),
    // even IHL starts payload at lane 6 (sh=6, room=2).
    const bool odd_ihl = (ihl_words & 1u) != 0;
    const std::size_t sh = odd_ihl ? 2 : 6;
    const std::size_t hdr_last_beat = payload_offset / 8;

    if (first_err) {
        ++stats_.drop_err;
        const std::size_t b = *first_err;
        std::size_t streamed = 0;
        if (b <= hdr_last_beat) {
            // Header error: emit only payload bytes present in hdr_last_beat (0..room).
            const std::size_t hdr_beat_end = std::min(frame.size(), (hdr_last_beat + 1) * 8);
            streamed = std::min(payload_len, hdr_beat_end - payload_offset);
        } else if (b * 8 < payload_offset + payload_len) {
            // Mid-payload error: cut-through word on beat b keeps carried residue + up to sh bytes.
            const std::size_t beat_end = std::min(frame.size(), b * 8 + sh);
            streamed = std::min(payload_len, beat_end - payload_offset);
        } else {
            // Error in trailing Ethernet padding (ST_HOLD): final word is already buffered and marked err.
            streamed = std::min(payload_len, available);
        }
        if (streamed == 0) {
            return std::nullopt;
        }
        return UdpPayload{frame.subspan(payload_offset, streamed), true, final_beat_err(streamed)};
    }

    if (truncated) {
        ++stats_.drop_len;
        if (available == 0) {
            return std::nullopt;
        }
        return UdpPayload{frame.subspan(payload_offset, available), true, final_beat_err(available)};
    }

    ++stats_.udp_pass;
    if (payload_len == 0) {  // No beats to stream, so the MoldUDP64 stage never sees this packet.
        return std::nullopt;
    }
    return UdpPayload{frame.subspan(payload_offset, payload_len), false, {}};
}

}  // namespace tickforge
