// Coupled tf_eth_udp_parser -> tf_moldudp64_parser wrapper for beat-level error parity testing.
module tb_beat_parity (
    input  logic        clk,
    input  logic        rst,
    input  logic        rx_valid,
    output logic        rx_ready,
    input  logic [63:0] rx_tdata,
    input  logic [7:0]  rx_tkeep,
    input  logic        rx_tlast,
    input  logic        rx_tuser_err,
    input  logic [31:0] rx_ts,

    output logic        obs_udp_valid,
    output logic        obs_udp_ready,
    output logic [63:0] obs_udp_tdata,
    output logic [7:0]  obs_udp_tkeep,
    output logic        obs_udp_tlast,
    output logic        obs_udp_tuser_err,

    output logic        raw_valid,
    input  logic        raw_ready,
    output logic [63:0] raw_tdata,
    output logic [7:0]  raw_tkeep,
    output logic        raw_tlast,
    output logic [63:0] raw_seq,

    output logic        req_valid,
    input  logic        req_ready,
    output logic [63:0] req_seq,
    output logic [15:0] req_count,

    output logic [31:0] eth_udp_pass,
    output logic [31:0] eth_drop_err,
    output logic [31:0] eth_drop_len,
    output logic [31:0] eth_drop_csum,

    output logic [31:0] mold_pkt,
    output logic [31:0] mold_msg_out,
    output logic [31:0] mold_hb,
    output logic [31:0] mold_bad_len,
    output logic [31:0] mold_truncated,
    output logic [31:0] mold_trailing_byte,
    output logic [31:0] mold_malformed_pkt,
    output logic [31:0] mold_pkt_err,
    output logic [31:0] mold_req_drop,
    output logic [63:0] mold_expected_seq
);
    logic        udp_valid, udp_ready, udp_tlast, udp_tuser_err;
    logic [63:0] udp_tdata;
    logic [7:0]  udp_tkeep;
    logic [31:0] udp_ts, raw_ts, eth_rx_pkt, eth_drop_eth, eth_drop_ip, eth_drop_frag, eth_drop_udp;
    logic [31:0] mold_eos, mold_gap, mold_dup_pkt, mold_dup_msg, mold_session_err;
    logic [15:0] udp_len, raw_msg_len;
    logic [79:0] req_session;
    logic        flag_gap_seen, flag_eos_seen;

    tf_eth_udp_parser u_eth (
        .clk               (clk),
        .rst               (rst),
        .cfg_filter_ip_en  (1'b0),
        .cfg_dst_ip        (32'd0),
        .cfg_filter_port_en(1'b0),
        .cfg_dst_port      (16'd0),
        .rx_valid          (rx_valid),
        .rx_ready          (rx_ready),
        .rx_tdata          (rx_tdata),
        .rx_tkeep          (rx_tkeep),
        .rx_tlast          (rx_tlast),
        .rx_tuser_err      (rx_tuser_err),
        .rx_ts             (rx_ts),
        .udp_valid         (udp_valid),
        .udp_ready         (udp_ready),
        .udp_tdata         (udp_tdata),
        .udp_tkeep         (udp_tkeep),
        .udp_tlast         (udp_tlast),
        .udp_tuser_err     (udp_tuser_err),
        .udp_ts            (udp_ts),
        .udp_len           (udp_len),
        .stat_rx_pkt_cnt   (eth_rx_pkt),
        .stat_udp_pass_cnt (eth_udp_pass),
        .stat_drop_err_cnt (eth_drop_err),
        .stat_drop_eth_cnt (eth_drop_eth),
        .stat_drop_ip_cnt  (eth_drop_ip),
        .stat_drop_csum_cnt(eth_drop_csum),
        .stat_drop_frag_cnt(eth_drop_frag),
        .stat_drop_udp_cnt (eth_drop_udp),
        .stat_drop_len_cnt (eth_drop_len)
    );

    tf_moldudp64_parser u_mold (
        .clk                   (clk),
        .rst                   (rst),
        .cfg_session_lock_en   (1'b0),
        .cfg_session_id        (80'd0),
        .cfg_seq_init_en       (1'b1),
        .cfg_seq_init          (64'd1),
        .cfg_drop_on_gap       (1'b0),
        .udp_valid             (udp_valid),
        .udp_ready             (udp_ready),
        .udp_tdata             (udp_tdata),
        .udp_tkeep             (udp_tkeep),
        .udp_tlast             (udp_tlast),
        .udp_tuser_err         (udp_tuser_err),
        .udp_ts                (udp_ts),
        .udp_len               (udp_len),
        .raw_valid             (raw_valid),
        .raw_ready             (raw_ready),
        .raw_tdata             (raw_tdata),
        .raw_tkeep             (raw_tkeep),
        .raw_tlast             (raw_tlast),
        .raw_seq               (raw_seq),
        .raw_msg_len           (raw_msg_len),
        .raw_ts                (raw_ts),
        .req_valid             (req_valid),
        .req_ready             (req_ready),
        .req_session           (req_session),
        .req_seq               (req_seq),
        .req_count             (req_count),
        .stat_pkt_cnt          (mold_pkt),
        .stat_msg_out_cnt      (mold_msg_out),
        .stat_hb_cnt           (mold_hb),
        .stat_eos_cnt          (mold_eos),
        .stat_gap_cnt          (mold_gap),
        .stat_dup_pkt_cnt      (mold_dup_pkt),
        .stat_dup_msg_cnt      (mold_dup_msg),
        .stat_bad_len_cnt      (mold_bad_len),
        .stat_truncated_cnt    (mold_truncated),
        .stat_trailing_byte_cnt(mold_trailing_byte),
        .stat_session_err_cnt  (mold_session_err),
        .stat_malformed_pkt_cnt(mold_malformed_pkt),
        .stat_pkt_err_cnt      (mold_pkt_err),
        .stat_req_drop_cnt     (mold_req_drop),
        .expected_seq          (mold_expected_seq),
        .flag_gap_seen         (flag_gap_seen),
        .flag_eos_seen         (flag_eos_seen)
    );

    assign obs_udp_valid     = udp_valid;
    assign obs_udp_ready     = udp_ready;
    assign obs_udp_tdata     = udp_tdata;
    assign obs_udp_tkeep     = udp_tkeep;
    assign obs_udp_tlast     = udp_tlast;
    assign obs_udp_tuser_err = udp_tuser_err;

    wire _unused_ok = &{1'b0, raw_ts, raw_msg_len, eth_rx_pkt, eth_drop_eth, eth_drop_ip,
                        eth_drop_frag, eth_drop_udp, mold_eos, mold_gap, mold_dup_pkt,
                        mold_dup_msg, mold_session_err, req_session, flag_gap_seen, flag_eos_seen};
endmodule
