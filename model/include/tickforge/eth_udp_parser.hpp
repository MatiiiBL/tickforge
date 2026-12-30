// Ethernet II / IPv4 / UDP parser. Mirrors tf_eth_udp_parser (docs/architecture.md 4.3).
#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "tickforge/types.hpp"

namespace tickforge {

struct UdpPayload {
    Bytes data;
    bool err = false;                    // udp_tuser_err: frame ended early or flagged by MAC.
    std::vector<std::uint8_t> beat_err;  // Per-64b-UDP-beat error flags (empty when clean).
};

class EthUdpParser {
public:
    struct Config {
        std::optional<std::uint32_t> dst_ip;    // set = cfg_filter_ip_en
        std::optional<std::uint16_t> dst_port;  // set = cfg_filter_port_en
    };

    // Every frame lands in exactly one of udp_pass or drop_*.
    struct Stats {
        std::uint64_t rx_pkt = 0;
        std::uint64_t udp_pass = 0;
        std::uint64_t drop_err = 0;   // rx_err
        std::uint64_t drop_eth = 0;   // ethertype
        std::uint64_t drop_ip = 0;    // version, IHL, destination IP
        std::uint64_t drop_csum = 0;  // IPv4 header checksum
        std::uint64_t drop_frag = 0;  // MF or fragment offset
        std::uint64_t drop_udp = 0;   // protocol, destination port
        std::uint64_t drop_len = 0;   // runt, inconsistent lengths, frame ended early

        template <class F>
        void visit(F&& f) const {
            f("stat_rx_pkt_cnt", rx_pkt);
            f("stat_udp_pass_cnt", udp_pass);
            f("stat_drop_err_cnt", drop_err);
            f("stat_drop_eth_cnt", drop_eth);
            f("stat_drop_ip_cnt", drop_ip);
            f("stat_drop_csum_cnt", drop_csum);
            f("stat_drop_frag_cnt", drop_frag);
            f("stat_drop_udp_cnt", drop_udp);
            f("stat_drop_len_cnt", drop_len);
        }
    };

    explicit EthUdpParser(const Config& config) : config_(config) {}

    // Returns the UDP payload with Ethernet padding stripped. A frame that ends after its payload
    // started (or carries rx_err) still yields its partial payload with err set, because the RTL is
    // cut-through and has already streamed those bytes. An empty payload yields nothing.
    std::optional<UdpPayload> parse(Bytes frame, bool rx_err = false);

    // Beat-accurate overload: rx_beat_err[b] != 0 marks 64-bit wire beat b (bytes [8*b .. 8*b+7])
    // as carrying rx_tuser_err = 1. Mirrors tf_eth_udp_parser cut-through header/payload/padding
    // error propagation across odd and even IPv4 IHL alignments.
    std::optional<UdpPayload> parse_beats(Bytes frame, std::span<const std::uint8_t> rx_beat_err);

    const Stats& stats() const { return stats_; }

private:
    Config config_;
    Stats stats_;
};

}  // namespace tickforge
