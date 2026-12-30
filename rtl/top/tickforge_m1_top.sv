// M1/M2 integration wrapper: RX FIFO -> Eth/UDP -> MoldUDP64 -> ITCH decoder -> symbol filter -> order book.
// Simulation and synthesis share the exact same pipeline.
// All ports flattened (no SV interfaces) for clean Yosys / Verilator / SymbiYosys compatibility.
module tickforge_m1_top #(
    parameter int RX_FIFO_DEPTH = 512,
    parameter int NUM_SYMBOLS   = tf_types_pkg::TF_NUM_SYMBOLS,
    parameter int TOP_K         = tf_types_pkg::TF_TOP_K,
    parameter int ORDER_SETS    = 2048,
    parameter int ORDER_WAYS    = 4,
    parameter int LEVEL_BANKS   = 16,
    parameter int LEVEL_ROWS    = 4
) (
    input  logic                                            clk,
    input  logic                                            rst,

    // Eth/UDP config
    input  logic                                            cfg_filter_ip_en,
    input  logic [31:0]                                     cfg_dst_ip,
    input  logic                                            cfg_filter_port_en,
    input  logic [15:0]                                     cfg_dst_port,

    // MoldUDP64 config
    input  logic [79:0]                                     cfg_session_id,
    input  logic                                            cfg_session_lock_en,
    input  logic                                            cfg_seq_init_en,
    input  logic [63:0]                                     cfg_seq_init,
    input  logic                                            cfg_drop_on_gap,

    // Symbol filter config
    input  logic [tf_types_pkg::TF_NUM_SYMBOLS-1:0]         cfg_sym_en,
    input  logic [tf_types_pkg::TF_NUM_SYMBOLS-1:0][63:0]   cfg_sym_name,
    input  logic [tf_types_pkg::TF_NUM_SYMBOLS-1:0]         cfg_static_locate_en,
    input  logic [tf_types_pkg::TF_NUM_SYMBOLS-1:0][15:0]   cfg_static_locate,
    input  logic                                            cfg_assume_trading_default,

    // 64-bit MSB-first Ethernet frame input stream
    input  logic                                            rx_valid,
    output logic                                            rx_ready,
    input  logic [63:0]                                     rx_tdata,
    input  logic [7:0]                                      rx_tkeep,
    input  logic                                            rx_tlast,
    input  logic                                            rx_tuser_err,

    // MoldUDP64 gap request sideband
    output logic                                            req_valid,
    input  logic                                            req_ready,
    output logic [79:0]                                     req_session,
    output logic [63:0]                                     req_seq,
    output logic [15:0]                                     req_count,

    // Order book update output stream
    output logic                                            bk_valid,
    input  logic                                            bk_ready,
    output tf_types_pkg::tf_book_update_t                   bk_upd,

    // Shared cycle counter & RX FIFO occupancy
    output logic [31:0]                                     cycle_cnt,
    output logic [$clog2(RX_FIFO_DEPTH+1)-1:0]              rx_fifo_count,
    output logic                                            rx_fifo_almost_full,

    // Eth/UDP stats
    output logic [31:0]                                     eth_rx_pkt_cnt,
    output logic [31:0]                                     eth_udp_pass_cnt,
    output logic [31:0]                                     eth_drop_err_cnt,
    output logic [31:0]                                     eth_drop_eth_cnt,
    output logic [31:0]                                     eth_drop_ip_cnt,
    output logic [31:0]                                     eth_drop_csum_cnt,
    output logic [31:0]                                     eth_drop_frag_cnt,
    output logic [31:0]                                     eth_drop_udp_cnt,
    output logic [31:0]                                     eth_drop_len_cnt,

    // MoldUDP64 stats
    output logic [31:0]                                     mold_pkt_cnt,
    output logic [31:0]                                     mold_msg_out_cnt,
    output logic [31:0]                                     mold_hb_cnt,
    output logic [31:0]                                     mold_eos_cnt,
    output logic [31:0]                                     mold_gap_cnt,
    output logic [31:0]                                     mold_dup_pkt_cnt,
    output logic [31:0]                                     mold_dup_msg_cnt,
    output logic [31:0]                                     mold_bad_len_cnt,
    output logic [31:0]                                     mold_truncated_cnt,
    output logic [31:0]                                     mold_trailing_byte_cnt,
    output logic [31:0]                                     mold_session_err_cnt,
    output logic [31:0]                                     mold_malformed_pkt_cnt,
    output logic [31:0]                                     mold_pkt_err_cnt,
    output logic [31:0]                                     mold_req_drop_cnt,
    output logic [63:0]                                     mold_expected_seq,
    output logic                                            mold_flag_gap_seen,
    output logic                                            mold_flag_eos_seen,

    // Decoder stats
    output logic [31:0]                                     dec_decoded_cnt,
    output logic [31:0]                                     dec_book_msg_cnt,
    output logic [31:0]                                     dec_nonbook_cnt,
    output logic [31:0]                                     dec_unknown_type_cnt,
    output logic [31:0]                                     dec_bad_len_cnt,
    output logic [31:0]                                     dec_bad_field_cnt,

    // Symbol filter stats
    output logic [31:0]                                     flt_pass_cnt,
    output logic [31:0]                                     flt_filtered_cnt,
    output logic [31:0]                                     flt_dir_bind_cnt,
    output logic [tf_types_pkg::TF_NUM_SYMBOLS-1:0]         flt_sym_locate_valid,
    output logic [tf_types_pkg::TF_NUM_SYMBOLS-1:0]         flt_sym_halted,
    output logic [7:0]                                      flt_last_sys_event,

    // Order book status & stats
    output logic                                            bk_init_done,
    output logic                                            bk_degraded,
    output logic                                            bk_flag_table_full,
    output logic                                            bk_flag_dup_ref,
    output logic                                            bk_flag_order_miss,
    output logic                                            bk_flag_over_exec,
    output logic                                            bk_flag_sym_mismatch,
    output logic                                            bk_flag_level_overflow,
    output logic [31:0]                                     bk_cmd_cnt,
    output logic [15:0]                                     bk_live_orders,
    output logic [15:0]                                     bk_peak_orders,
    output logic [31:0]                                     bk_collision_cnt,
    output logic [31:0]                                     bk_table_full_cnt,
    output logic [31:0]                                     bk_dup_ref_cnt,
    output logic [31:0]                                     bk_order_miss_cnt,
    output logic [31:0]                                     bk_over_exec_cnt,
    output logic [31:0]                                     bk_zero_qty_cnt,
    output logic [31:0]                                     bk_sym_mismatch_cnt,
    output logic [31:0]                                     bk_level_overflow_cnt,
    output logic [31:0]                                     bk_level_evict_cnt,
    output logic [31:0]                                     bk_level_miss_cnt,
    output logic [31:0]                                     bk_qty_overflow_cnt,
    output logic [63:0]                                     bk_last_full_ref
);
    localparam int RX_FIFO_W = 64 + 8 + 1 + 1 + 32; // 106 bits

    // Free-running cycle counter stamped onto each arriving RX beat before the FIFO.
    always_ff @(posedge clk) begin
        if (rst) cycle_cnt <= 32'd0;
        else     cycle_cnt <= cycle_cnt + 32'd1;
    end

    logic [RX_FIFO_W-1:0] rx_fifo_in, rx_fifo_out;
    logic                 rx_f_valid, rx_f_ready;
    assign rx_fifo_in = {rx_tdata, rx_tkeep, rx_tlast, rx_tuser_err, cycle_cnt};

    tf_fifo_sync #(
        .WIDTH              (RX_FIFO_W),
        .DEPTH              (RX_FIFO_DEPTH),
        .ALMOST_FULL_THRESH (RX_FIFO_DEPTH - 16)
    ) u_rx_fifo (
        .clk         (clk),
        .rst         (rst),
        .in_valid    (rx_valid),
        .in_ready    (rx_ready),
        .in_data     (rx_fifo_in),
        .out_valid   (rx_f_valid),
        .out_ready   (rx_f_ready),
        .out_data    (rx_fifo_out),
        .count       (rx_fifo_count),
        .almost_full (rx_fifo_almost_full)
    );

    logic [63:0] f_tdata;
    logic [7:0]  f_tkeep;
    logic        f_tlast, f_tuser_err;
    logic [31:0] f_ts;
    assign {f_tdata, f_tkeep, f_tlast, f_tuser_err, f_ts} = rx_fifo_out;

    // Eth/UDP -> MoldUDP64
    logic        udp_valid, udp_ready;
    logic [63:0] udp_tdata;
    logic [7:0]  udp_tkeep;
    logic        udp_tlast, udp_tuser_err;
    logic [31:0] udp_ts;
    logic [15:0] udp_len;

    tf_eth_udp_parser u_eth (
        .clk                (clk),
        .rst                (rst),
        .cfg_filter_ip_en   (cfg_filter_ip_en),
        .cfg_dst_ip         (cfg_dst_ip),
        .cfg_filter_port_en (cfg_filter_port_en),
        .cfg_dst_port       (cfg_dst_port),
        .rx_valid           (rx_f_valid),
        .rx_ready           (rx_f_ready),
        .rx_tdata           (f_tdata),
        .rx_tkeep           (f_tkeep),
        .rx_tlast           (f_tlast),
        .rx_tuser_err       (f_tuser_err),
        .rx_ts              (f_ts),
        .udp_valid          (udp_valid),
        .udp_ready          (udp_ready),
        .udp_tdata          (udp_tdata),
        .udp_tkeep          (udp_tkeep),
        .udp_tlast          (udp_tlast),
        .udp_tuser_err      (udp_tuser_err),
        .udp_ts             (udp_ts),
        .udp_len            (udp_len),
        .stat_rx_pkt_cnt    (eth_rx_pkt_cnt),
        .stat_udp_pass_cnt  (eth_udp_pass_cnt),
        .stat_drop_err_cnt  (eth_drop_err_cnt),
        .stat_drop_eth_cnt  (eth_drop_eth_cnt),
        .stat_drop_ip_cnt   (eth_drop_ip_cnt),
        .stat_drop_csum_cnt (eth_drop_csum_cnt),
        .stat_drop_frag_cnt (eth_drop_frag_cnt),
        .stat_drop_udp_cnt  (eth_drop_udp_cnt),
        .stat_drop_len_cnt  (eth_drop_len_cnt)
    );

    // MoldUDP64 -> ITCH decoder
    logic        raw_valid, raw_ready;
    logic [63:0] raw_tdata;
    logic [7:0]  raw_tkeep;
    logic        raw_tlast;
    logic [63:0] raw_seq;
    logic [15:0] raw_msg_len;
    logic [31:0] raw_ts;

    tf_moldudp64_parser u_mold (
        .clk                    (clk),
        .rst                    (rst),
        .cfg_session_id         (cfg_session_id),
        .cfg_session_lock_en    (cfg_session_lock_en),
        .cfg_seq_init_en        (cfg_seq_init_en),
        .cfg_seq_init           (cfg_seq_init),
        .cfg_drop_on_gap        (cfg_drop_on_gap),
        .udp_valid              (udp_valid),
        .udp_ready              (udp_ready),
        .udp_tdata              (udp_tdata),
        .udp_tkeep              (udp_tkeep),
        .udp_tlast              (udp_tlast),
        .udp_tuser_err          (udp_tuser_err),
        .udp_ts                 (udp_ts),
        .udp_len                (udp_len),
        .raw_valid              (raw_valid),
        .raw_ready              (raw_ready),
        .raw_tdata              (raw_tdata),
        .raw_tkeep              (raw_tkeep),
        .raw_tlast              (raw_tlast),
        .raw_seq                (raw_seq),
        .raw_msg_len            (raw_msg_len),
        .raw_ts                 (raw_ts),
        .req_valid              (req_valid),
        .req_ready              (req_ready),
        .req_session            (req_session),
        .req_seq                (req_seq),
        .req_count              (req_count),
        .stat_pkt_cnt           (mold_pkt_cnt),
        .stat_msg_out_cnt       (mold_msg_out_cnt),
        .stat_hb_cnt            (mold_hb_cnt),
        .stat_eos_cnt           (mold_eos_cnt),
        .stat_gap_cnt           (mold_gap_cnt),
        .stat_dup_pkt_cnt       (mold_dup_pkt_cnt),
        .stat_dup_msg_cnt       (mold_dup_msg_cnt),
        .stat_bad_len_cnt       (mold_bad_len_cnt),
        .stat_truncated_cnt     (mold_truncated_cnt),
        .stat_trailing_byte_cnt (mold_trailing_byte_cnt),
        .stat_session_err_cnt   (mold_session_err_cnt),
        .stat_malformed_pkt_cnt (mold_malformed_pkt_cnt),
        .stat_pkt_err_cnt       (mold_pkt_err_cnt),
        .stat_req_drop_cnt      (mold_req_drop_cnt),
        .expected_seq           (mold_expected_seq),
        .flag_gap_seen          (mold_flag_gap_seen),
        .flag_eos_seen          (mold_flag_eos_seen)
    );

    // ITCH decoder -> symbol filter
    logic                       dec_valid, dec_ready;
    tf_types_pkg::tf_itch_msg_t dec_msg;

    tf_itch_decoder u_dec (
        .clk                   (clk),
        .rst                   (rst),
        .raw_valid             (raw_valid),
        .raw_ready             (raw_ready),
        .raw_tdata             (raw_tdata),
        .raw_tkeep             (raw_tkeep),
        .raw_tlast             (raw_tlast),
        .raw_seq               (raw_seq),
        .raw_msg_len           (raw_msg_len),
        .raw_ts                (raw_ts),
        .dec_valid             (dec_valid),
        .dec_ready             (dec_ready),
        .dec_msg               (dec_msg),
        .stat_decoded_cnt      (dec_decoded_cnt),
        .stat_book_msg_cnt     (dec_book_msg_cnt),
        .stat_nonbook_cnt      (dec_nonbook_cnt),
        .stat_unknown_type_cnt (dec_unknown_type_cnt),
        .stat_bad_len_cnt      (dec_bad_len_cnt),
        .stat_bad_field_cnt    (dec_bad_field_cnt)
    );

    // Symbol filter -> order book
    logic                       cmd_valid, cmd_ready;
    tf_types_pkg::tf_book_cmd_t cmd_msg;

    tf_symbol_filter u_flt (
        .clk                        (clk),
        .rst                        (rst),
        .cfg_sym_en                 (cfg_sym_en),
        .cfg_sym_name               (cfg_sym_name),
        .cfg_static_locate_en       (cfg_static_locate_en),
        .cfg_static_locate          (cfg_static_locate),
        .cfg_assume_trading_default (cfg_assume_trading_default),
        .dec_valid                  (dec_valid),
        .dec_ready                  (dec_ready),
        .dec_msg                    (dec_msg),
        .cmd_valid                  (cmd_valid),
        .cmd_ready                  (cmd_ready),
        .cmd_msg                    (cmd_msg),
        .stat_pass_cnt              (flt_pass_cnt),
        .stat_filtered_cnt          (flt_filtered_cnt),
        .stat_dir_bind_cnt          (flt_dir_bind_cnt),
        .sym_locate_valid           (flt_sym_locate_valid),
        .sym_halted                 (flt_sym_halted),
        .last_sys_event             (flt_last_sys_event)
    );

    tf_order_book #(
        .NUM_SYMBOLS (NUM_SYMBOLS),
        .TOP_K       (TOP_K),
        .ORDER_SETS  (ORDER_SETS),
        .ORDER_WAYS  (ORDER_WAYS),
        .LEVEL_BANKS (LEVEL_BANKS),
        .LEVEL_ROWS  (LEVEL_ROWS)
    ) u_book (
        .clk                     (clk),
        .rst                     (rst),
        .cmd_valid               (cmd_valid),
        .cmd_ready               (cmd_ready),
        .cmd_msg                 (cmd_msg),
        .bk_valid                (bk_valid),
        .bk_ready                (bk_ready),
        .bk_upd                  (bk_upd),
        .init_done               (bk_init_done),
        .book_degraded           (bk_degraded),
        .flag_table_full         (bk_flag_table_full),
        .flag_dup_ref            (bk_flag_dup_ref),
        .flag_order_miss         (bk_flag_order_miss),
        .flag_over_exec          (bk_flag_over_exec),
        .flag_sym_mismatch       (bk_flag_sym_mismatch),
        .flag_level_overflow     (bk_flag_level_overflow),
        .stat_cmd_cnt            (bk_cmd_cnt),
        .stat_live_orders        (bk_live_orders),
        .stat_peak_orders        (bk_peak_orders),
        .stat_collision_cnt      (bk_collision_cnt),
        .stat_table_full_cnt     (bk_table_full_cnt),
        .stat_dup_ref_cnt        (bk_dup_ref_cnt),
        .stat_order_miss_cnt     (bk_order_miss_cnt),
        .stat_over_exec_cnt      (bk_over_exec_cnt),
        .stat_zero_qty_cnt       (bk_zero_qty_cnt),
        .stat_sym_mismatch_cnt   (bk_sym_mismatch_cnt),
        .stat_level_overflow_cnt (bk_level_overflow_cnt),
        .stat_level_evict_cnt    (bk_level_evict_cnt),
        .stat_level_miss_cnt     (bk_level_miss_cnt),
        .stat_qty_overflow_cnt   (bk_qty_overflow_cnt),
        .last_full_ref           (bk_last_full_ref)
    );

endmodule
