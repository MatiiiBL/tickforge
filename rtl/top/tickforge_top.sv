// Full tickforge pipeline:
// RX FIFO -> Eth/UDP -> MoldUDP64 -> ITCH decoder -> symbol filter -> order book
//         -> strategy -> risk check -> OUCH 5.0 encoder (47 B Enter Order 'O').
//
// Simulation only: no exchange connectivity, no broker, no real orders.
// Built-in cycle latency trackers subtract the captured RX-beat timestamp carried alongside each
// message; note that carried-over words in tf_eth_udp_parser can stamp up to one RX beat late, so
// headline simulation latency is always cross-checked externally from seq and exact wire-beat cycle.
module tickforge_top #(
    parameter int RX_FIFO_DEPTH = 512,
    parameter int NUM_SYMBOLS   = tf_types_pkg::TF_NUM_SYMBOLS,
    parameter int TOP_K         = tf_types_pkg::TF_TOP_K,
    parameter int ORDER_SETS    = 2048,
    parameter int ORDER_WAYS    = 4,
    parameter int LEVEL_BANKS   = 16,
    parameter int LEVEL_ROWS    = 4,
    parameter int RATE_SLOTS    = 16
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

    // Strategy config
    input  logic                                            cfg_strat_en,
    input  logic                                            cfg_halt_on_degraded,
    input  logic                                            cfg_eval_on_any,
    input  logic                                            cfg_edge_only,
    input  logic                                            cfg_aggressive,
    input  logic [7:0]                                      cfg_imb_num,
    input  logic [7:0]                                      cfg_imb_den,
    input  logic [31:0]                                     cfg_min_depth,
    input  logic [31:0]                                     cfg_max_spread,
    input  logic [31:0]                                     cfg_order_qty,
    input  logic [31:0]                                     cfg_cooldown_cycles,

    // Risk config
    input  logic                                            cfg_kill_switch,
    input  logic                                            cfg_kill_clear,
    input  logic [31:0]                                     cfg_max_order_qty,
    input  logic [31:0]                                     cfg_max_pos,
    input  logic [NUM_SYMBOLS-1:0][31:0]                    cfg_price_min,
    input  logic [NUM_SYMBOLS-1:0][31:0]                    cfg_price_max,
    input  logic                                            cfg_rate_en,
    input  logic [$clog2(RATE_SLOTS+1)-1:0]                 cfg_max_orders_per_win,
    input  logic [31:0]                                     cfg_rate_window_cycles,

    // OUCH config
    input  logic [7:0]                                      cfg_tif,

    // RX Ethernet frame stream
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

    // Risk reject sideband
    output logic                                            rej_valid,
    output logic [4:0]                                      rej_reason,
    output logic [63:0]                                     rej_seq,
    output logic [tf_types_pkg::TF_SYM_W-1:0]               rej_sym,

    // TX OUCH 5.0 Enter Order stream
    output logic                                            tx_valid,
    input  logic                                            tx_ready,
    output logic [63:0]                                     tx_tdata,
    output logic [7:0]                                      tx_tkeep,
    output logic                                            tx_tlast,
    output logic [31:0]                                     tx_ts,
    output logic [31:0]                                     tx_user_ref,
    output logic [63:0]                                     tx_seq,

    // Observation tap for book updates (does not stall downstream)
    output logic                                            mon_bk_valid,
    output tf_types_pkg::tf_book_update_t                   mon_bk_upd,

    // Cycle counter & latency monitors
    output logic [31:0]                                     cycle_cnt,
    output logic [31:0]                                     lat_first_beat,
    output logic [31:0]                                     lat_last_beat,
    output logic [31:0]                                     lat_min_first,
    output logic [31:0]                                     lat_max_first,
    output logic [31:0]                                     lat_min_last,
    output logic [31:0]                                     lat_max_last,
    output logic                                            lat_seen,

    // Status & counters
    output logic [$clog2(RX_FIFO_DEPTH+1)-1:0]              rx_fifo_count,
    output logic                                            rx_fifo_almost_full,
    output logic [31:0]                                     eth_rx_pkt_cnt,
    output logic [31:0]                                     eth_udp_pass_cnt,
    output logic [31:0]                                     eth_drop_err_cnt,
    output logic [31:0]                                     eth_drop_eth_cnt,
    output logic [31:0]                                     eth_drop_ip_cnt,
    output logic [31:0]                                     eth_drop_csum_cnt,
    output logic [31:0]                                     eth_drop_frag_cnt,
    output logic [31:0]                                     eth_drop_udp_cnt,
    output logic [31:0]                                     eth_drop_len_cnt,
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
    output logic [31:0]                                     dec_decoded_cnt,
    output logic [31:0]                                     dec_book_msg_cnt,
    output logic [31:0]                                     dec_nonbook_cnt,
    output logic [31:0]                                     dec_unknown_type_cnt,
    output logic [31:0]                                     dec_bad_len_cnt,
    output logic [31:0]                                     dec_bad_field_cnt,
    output logic [31:0]                                     flt_pass_cnt,
    output logic [31:0]                                     flt_filtered_cnt,
    output logic [31:0]                                     flt_dir_bind_cnt,
    output logic [tf_types_pkg::TF_NUM_SYMBOLS-1:0]         flt_sym_locate_valid,
    output logic [tf_types_pkg::TF_NUM_SYMBOLS-1:0]         flt_sym_halted,
    output logic [7:0]                                      flt_last_sys_event,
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
    output logic [63:0]                                     bk_last_full_ref,
    output logic [31:0]                                     strat_eval_cnt,
    output logic [31:0]                                     strat_buy_sig_cnt,
    output logic [31:0]                                     strat_sell_sig_cnt,
    output logic [31:0]                                     strat_cooldown_skip_cnt,
    output logic                                            risk_kill_latched,
    output logic [NUM_SYMBOLS-1:0][31:0]                    risk_pos,
    output logic [31:0]                                     risk_pass_cnt,
    output logic [31:0]                                     risk_reject_cnt,
    output logic [31:0]                                     risk_rej_kill_cnt,
    output logic [31:0]                                     risk_rej_size_cnt,
    output logic [31:0]                                     risk_rej_pos_cnt,
    output logic [31:0]                                     risk_rej_price_cnt,
    output logic [31:0]                                     risk_rej_rate_cnt,
    output logic [31:0]                                     ouch_tx_order_cnt,
    output logic [31:0]                                     ouch_last_user_ref,
    output logic                                            ouch_flag_ref_exhausted
);
    logic                          bk_valid, bk_ready;
    tf_types_pkg::tf_book_update_t bk_upd;

    tickforge_m1_top #(
        .RX_FIFO_DEPTH (RX_FIFO_DEPTH),
        .NUM_SYMBOLS   (NUM_SYMBOLS),
        .TOP_K         (TOP_K),
        .ORDER_SETS    (ORDER_SETS),
        .ORDER_WAYS    (ORDER_WAYS),
        .LEVEL_BANKS   (LEVEL_BANKS),
        .LEVEL_ROWS    (LEVEL_ROWS)
    ) u_front (
        .clk                        (clk),
        .rst                        (rst),
        .cfg_filter_ip_en           (cfg_filter_ip_en),
        .cfg_dst_ip                 (cfg_dst_ip),
        .cfg_filter_port_en         (cfg_filter_port_en),
        .cfg_dst_port               (cfg_dst_port),
        .cfg_session_id             (cfg_session_id),
        .cfg_session_lock_en        (cfg_session_lock_en),
        .cfg_seq_init_en            (cfg_seq_init_en),
        .cfg_seq_init               (cfg_seq_init),
        .cfg_drop_on_gap            (cfg_drop_on_gap),
        .cfg_sym_en                 (cfg_sym_en),
        .cfg_sym_name               (cfg_sym_name),
        .cfg_static_locate_en       (cfg_static_locate_en),
        .cfg_static_locate          (cfg_static_locate),
        .cfg_assume_trading_default (cfg_assume_trading_default),
        .rx_valid                   (rx_valid),
        .rx_ready                   (rx_ready),
        .rx_tdata                   (rx_tdata),
        .rx_tkeep                   (rx_tkeep),
        .rx_tlast                   (rx_tlast),
        .rx_tuser_err               (rx_tuser_err),
        .req_valid                  (req_valid),
        .req_ready                  (req_ready),
        .req_session                (req_session),
        .req_seq                    (req_seq),
        .req_count                  (req_count),
        .bk_valid                   (bk_valid),
        .bk_ready                   (bk_ready),
        .bk_upd                     (bk_upd),
        .cycle_cnt                  (cycle_cnt),
        .rx_fifo_count              (rx_fifo_count),
        .rx_fifo_almost_full        (rx_fifo_almost_full),
        .eth_rx_pkt_cnt             (eth_rx_pkt_cnt),
        .eth_udp_pass_cnt           (eth_udp_pass_cnt),
        .eth_drop_err_cnt           (eth_drop_err_cnt),
        .eth_drop_eth_cnt           (eth_drop_eth_cnt),
        .eth_drop_ip_cnt            (eth_drop_ip_cnt),
        .eth_drop_csum_cnt          (eth_drop_csum_cnt),
        .eth_drop_frag_cnt          (eth_drop_frag_cnt),
        .eth_drop_udp_cnt           (eth_drop_udp_cnt),
        .eth_drop_len_cnt           (eth_drop_len_cnt),
        .mold_pkt_cnt               (mold_pkt_cnt),
        .mold_msg_out_cnt           (mold_msg_out_cnt),
        .mold_hb_cnt                (mold_hb_cnt),
        .mold_eos_cnt               (mold_eos_cnt),
        .mold_gap_cnt               (mold_gap_cnt),
        .mold_dup_pkt_cnt           (mold_dup_pkt_cnt),
        .mold_dup_msg_cnt           (mold_dup_msg_cnt),
        .mold_bad_len_cnt           (mold_bad_len_cnt),
        .mold_truncated_cnt         (mold_truncated_cnt),
        .mold_trailing_byte_cnt     (mold_trailing_byte_cnt),
        .mold_session_err_cnt       (mold_session_err_cnt),
        .mold_malformed_pkt_cnt     (mold_malformed_pkt_cnt),
        .mold_pkt_err_cnt           (mold_pkt_err_cnt),
        .mold_req_drop_cnt          (mold_req_drop_cnt),
        .mold_expected_seq          (mold_expected_seq),
        .mold_flag_gap_seen         (mold_flag_gap_seen),
        .mold_flag_eos_seen         (mold_flag_eos_seen),
        .dec_decoded_cnt            (dec_decoded_cnt),
        .dec_book_msg_cnt           (dec_book_msg_cnt),
        .dec_nonbook_cnt            (dec_nonbook_cnt),
        .dec_unknown_type_cnt       (dec_unknown_type_cnt),
        .dec_bad_len_cnt            (dec_bad_len_cnt),
        .dec_bad_field_cnt          (dec_bad_field_cnt),
        .flt_pass_cnt               (flt_pass_cnt),
        .flt_filtered_cnt           (flt_filtered_cnt),
        .flt_dir_bind_cnt           (flt_dir_bind_cnt),
        .flt_sym_locate_valid       (flt_sym_locate_valid),
        .flt_sym_halted             (flt_sym_halted),
        .flt_last_sys_event         (flt_last_sys_event),
        .bk_init_done               (bk_init_done),
        .bk_degraded                (bk_degraded),
        .bk_flag_table_full         (bk_flag_table_full),
        .bk_flag_dup_ref            (bk_flag_dup_ref),
        .bk_flag_order_miss         (bk_flag_order_miss),
        .bk_flag_over_exec          (bk_flag_over_exec),
        .bk_flag_sym_mismatch       (bk_flag_sym_mismatch),
        .bk_flag_level_overflow     (bk_flag_level_overflow),
        .bk_cmd_cnt                 (bk_cmd_cnt),
        .bk_live_orders             (bk_live_orders),
        .bk_peak_orders             (bk_peak_orders),
        .bk_collision_cnt           (bk_collision_cnt),
        .bk_table_full_cnt          (bk_table_full_cnt),
        .bk_dup_ref_cnt             (bk_dup_ref_cnt),
        .bk_order_miss_cnt          (bk_order_miss_cnt),
        .bk_over_exec_cnt           (bk_over_exec_cnt),
        .bk_zero_qty_cnt            (bk_zero_qty_cnt),
        .bk_sym_mismatch_cnt        (bk_sym_mismatch_cnt),
        .bk_level_overflow_cnt      (bk_level_overflow_cnt),
        .bk_level_evict_cnt         (bk_level_evict_cnt),
        .bk_level_miss_cnt          (bk_level_miss_cnt),
        .bk_qty_overflow_cnt        (bk_qty_overflow_cnt),
        .bk_last_full_ref           (bk_last_full_ref)
    );

    assign mon_bk_valid = bk_valid && bk_ready;
    assign mon_bk_upd   = bk_upd;

    logic                        ord_valid, ord_ready;
    tf_types_pkg::tf_order_req_t ord_req;

    tf_strategy #(
        .NUM_SYMBOLS (NUM_SYMBOLS)
    ) u_strat (
        .clk                    (clk),
        .rst                    (rst),
        .cycle_cnt              (cycle_cnt),
        .cfg_strat_en           (cfg_strat_en),
        .cfg_halt_on_degraded   (cfg_halt_on_degraded),
        .cfg_eval_on_any        (cfg_eval_on_any),
        .cfg_edge_only          (cfg_edge_only),
        .cfg_aggressive         (cfg_aggressive),
        .cfg_imb_num            (cfg_imb_num),
        .cfg_imb_den            (cfg_imb_den),
        .cfg_min_depth          (cfg_min_depth),
        .cfg_max_spread         (cfg_max_spread),
        .cfg_order_qty          (cfg_order_qty),
        .cfg_cooldown_cycles    (cfg_cooldown_cycles),
        .bk_valid               (bk_valid),
        .bk_ready               (bk_ready),
        .bk_upd                 (bk_upd),
        .ord_valid              (ord_valid),
        .ord_ready              (ord_ready),
        .ord_req                (ord_req),
        .stat_eval_cnt          (strat_eval_cnt),
        .stat_buy_sig_cnt       (strat_buy_sig_cnt),
        .stat_sell_sig_cnt      (strat_sell_sig_cnt),
        .stat_cooldown_skip_cnt (strat_cooldown_skip_cnt)
    );

    logic                        pass_valid, pass_ready;
    tf_types_pkg::tf_order_req_t pass_req;

    tf_risk_check #(
        .NUM_SYMBOLS (NUM_SYMBOLS),
        .RATE_SLOTS  (RATE_SLOTS)
    ) u_risk (
        .clk                    (clk),
        .rst                    (rst),
        .cycle_cnt              (cycle_cnt),
        .cfg_kill_switch        (cfg_kill_switch),
        .cfg_kill_clear         (cfg_kill_clear),
        .cfg_max_order_qty      (cfg_max_order_qty),
        .cfg_max_pos            (cfg_max_pos),
        .cfg_price_min          (cfg_price_min),
        .cfg_price_max          (cfg_price_max),
        .cfg_rate_en            (cfg_rate_en),
        .cfg_max_orders_per_win (cfg_max_orders_per_win),
        .cfg_rate_window_cycles (cfg_rate_window_cycles),
        .ord_valid              (ord_valid),
        .ord_ready              (ord_ready),
        .ord_req                (ord_req),
        .pass_valid             (pass_valid),
        .pass_ready             (pass_ready),
        .pass_req               (pass_req),
        .rej_valid              (rej_valid),
        .rej_reason             (rej_reason),
        .rej_seq                (rej_seq),
        .rej_sym                (rej_sym),
        .kill_latched           (risk_kill_latched),
        .pos                    (risk_pos),
        .stat_pass_cnt          (risk_pass_cnt),
        .stat_reject_cnt        (risk_reject_cnt),
        .stat_rej_kill_cnt      (risk_rej_kill_cnt),
        .stat_rej_size_cnt      (risk_rej_size_cnt),
        .stat_rej_pos_cnt       (risk_rej_pos_cnt),
        .stat_rej_price_cnt     (risk_rej_price_cnt),
        .stat_rej_rate_cnt      (risk_rej_rate_cnt)
    );

    tf_ouch_encoder u_ouch (
        .clk                (clk),
        .rst                (rst),
        .cfg_tif            (cfg_tif),
        .pass_valid         (pass_valid),
        .pass_ready         (pass_ready),
        .pass_req           (pass_req),
        .tx_valid           (tx_valid),
        .tx_ready           (tx_ready),
        .tx_tdata           (tx_tdata),
        .tx_tkeep           (tx_tkeep),
        .tx_tlast           (tx_tlast),
        .tx_ts              (tx_ts),
        .tx_user_ref        (tx_user_ref),
        .tx_seq             (tx_seq),
        .stat_tx_order_cnt  (ouch_tx_order_cnt),
        .last_user_ref      (ouch_last_user_ref),
        .flag_ref_exhausted (ouch_flag_ref_exhausted)
    );

    // Built-in per-order cycle latency monitor (uses tx_ts carried from RX FIFO).
    logic tx_in_pkt_q;
    logic first_seen_q;
    logic [31:0] cur_lat;
    assign cur_lat = cycle_cnt - tx_ts;

    always_ff @(posedge clk) begin
        if (rst) begin
            tx_in_pkt_q    <= 1'b0;
            first_seen_q   <= 1'b0;
            lat_seen       <= 1'b0;
            lat_first_beat <= 32'd0;
            lat_last_beat  <= 32'd0;
            lat_min_first  <= 32'hFFFF_FFFF;
            lat_max_first  <= 32'd0;
            lat_min_last   <= 32'hFFFF_FFFF;
            lat_max_last   <= 32'd0;
        end else if (tx_valid && tx_ready) begin
            if (!tx_in_pkt_q) begin
                lat_first_beat <= cur_lat;
                first_seen_q   <= 1'b1;
                if (!first_seen_q || cur_lat < lat_min_first) lat_min_first <= cur_lat;
                if (!first_seen_q || cur_lat > lat_max_first) lat_max_first <= cur_lat;
            end
            if (tx_tlast) begin
                tx_in_pkt_q   <= 1'b0;
                lat_last_beat <= cur_lat;
                lat_seen      <= 1'b1;
                if (!lat_seen || cur_lat < lat_min_last) lat_min_last <= cur_lat;
                if (!lat_seen || cur_lat > lat_max_last) lat_max_last <= cur_lat;
            end else begin
                tx_in_pkt_q <= 1'b1;
            end
        end
    end

endmodule
