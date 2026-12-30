// Formal harness for tf_strategy + tf_ouch_encoder handshake, reset, framing, and UserRefNum rules.
module strat_ouch_formal (
    input logic                          clk,
    input logic                          rst,
    input logic                          cfg_strat_en,
    input logic                          cfg_halt_on_degraded,
    input logic                          cfg_eval_on_any,
    input logic                          cfg_edge_only,
    input logic                          cfg_aggressive,
    input logic [7:0]                    cfg_imb_num,
    input logic [7:0]                    cfg_imb_den,
    input logic [31:0]                   cfg_min_depth,
    input logic [31:0]                   cfg_max_spread,
    input logic [31:0]                   cfg_order_qty,
    input logic [31:0]                   cfg_cooldown_cycles,
    input logic [7:0]                    cfg_tif,
    input logic                          bk_valid,
    input tf_types_pkg::tf_book_update_t bk_upd,
    input logic                          tx_ready
);
    logic [31:0] cycle_cnt;
    always_ff @(posedge clk) begin
        if (rst) cycle_cnt <= 32'd0;
        else     cycle_cnt <= cycle_cnt + 32'd1;
    end

    logic                        bk_ready, ord_valid, ord_ready;
    tf_types_pkg::tf_order_req_t ord_req;
    logic [31:0]                 stat_eval_cnt, stat_buy_sig_cnt, stat_sell_sig_cnt, stat_cooldown_skip_cnt;

    tf_strategy #(.NUM_SYMBOLS(2)) u_strat (
        .clk(clk), .rst(rst), .cycle_cnt(cycle_cnt),
        .cfg_strat_en(cfg_strat_en), .cfg_halt_on_degraded(cfg_halt_on_degraded),
        .cfg_eval_on_any(cfg_eval_on_any), .cfg_edge_only(cfg_edge_only),
        .cfg_aggressive(cfg_aggressive), .cfg_imb_num(cfg_imb_num), .cfg_imb_den(cfg_imb_den),
        .cfg_min_depth(cfg_min_depth), .cfg_max_spread(cfg_max_spread),
        .cfg_order_qty(cfg_order_qty), .cfg_cooldown_cycles(cfg_cooldown_cycles),
        .bk_valid(bk_valid), .bk_ready(bk_ready), .bk_upd(bk_upd),
        .ord_valid(ord_valid), .ord_ready(ord_ready), .ord_req(ord_req),
        .stat_eval_cnt(stat_eval_cnt), .stat_buy_sig_cnt(stat_buy_sig_cnt),
        .stat_sell_sig_cnt(stat_sell_sig_cnt), .stat_cooldown_skip_cnt(stat_cooldown_skip_cnt)
    );

    logic        tx_valid, tx_tlast, flag_ref_exhausted;
    logic [63:0] tx_tdata, tx_seq;
    logic [7:0]  tx_tkeep;
    logic [31:0] tx_ts, tx_user_ref, stat_tx_order_cnt, last_user_ref;

    tf_ouch_encoder u_ouch (
        .clk(clk), .rst(rst), .cfg_tif(cfg_tif),
        .pass_valid(ord_valid), .pass_ready(ord_ready), .pass_req(ord_req),
        .tx_valid(tx_valid), .tx_ready(tx_ready), .tx_tdata(tx_tdata),
        .tx_tkeep(tx_tkeep), .tx_tlast(tx_tlast), .tx_ts(tx_ts),
        .tx_user_ref(tx_user_ref), .tx_seq(tx_seq),
        .stat_tx_order_cnt(stat_tx_order_cnt), .last_user_ref(last_user_ref),
        .flag_ref_exhausted(flag_ref_exhausted)
    );

    logic f_past_valid = 1'b0;
    always_ff @(posedge clk) f_past_valid <= 1'b1;

    always_comb begin
        if (!f_past_valid) assume (rst);
        assume (bk_upd.sym_idx < 3'd2);
    end

    logic [2:0] beat_idx;
    logic [31:0] prev_ref;
    always_ff @(posedge clk) begin
        if (rst) begin
            beat_idx <= 3'd0;
            prev_ref <= 32'd0;
        end else if (tx_valid && tx_ready) begin
            if (tx_tlast) begin
                beat_idx <= 3'd0;
                prev_ref <= tx_user_ref;
            end else begin
                beat_idx <= beat_idx + 3'd1;
            end
        end
    end

    always_ff @(posedge clk) begin
        if (f_past_valid && $past(rst)) begin
            assert (!ord_valid);
            assert (!tx_valid);
            assert (!flag_ref_exhausted);
        end
        if (f_past_valid && !$past(rst) && !rst) begin
            if ($past(ord_valid && !ord_ready)) begin
                assert (ord_valid);
                assert (ord_req == $past(ord_req));
            end
            if ($past(tx_valid && !tx_ready)) begin
                assert (tx_valid);
                assert (tx_tdata == $past(tx_tdata));
                assert (tx_tkeep == $past(tx_tkeep));
                assert (tx_tlast == $past(tx_tlast));
                assert (tx_ts == $past(tx_ts));
                assert (tx_user_ref == $past(tx_user_ref));
                assert (tx_seq == $past(tx_seq));
            end
        end
        if (!rst && tx_valid) begin
            // Strictly 6 beats (47 B), valid UserRefNum, never 0 or 0xFFFFFFFF
            assert (tx_user_ref >= 32'd1 && tx_user_ref < 32'hFFFF_FFFF);
            if (beat_idx == 3'd0) begin
                assert (tx_tdata[63:56] == 8'h4F); // 'O'
                assert (tx_user_ref > prev_ref);
                assert (tx_tdata[55:24] == tx_user_ref);
                assert (tx_tdata[23:16] == 8'h42 || tx_tdata[23:16] == 8'h53); // 'B' / 'S'
            end
            if (beat_idx == 3'd3) begin
                assert (tx_tdata[39:0] == 40'h5950_4E4E_54); // 'Y','P','N','N','T'
            end
            if (beat_idx == 3'd4) begin
                assert (tx_tdata[63:24] == 40'h4630_3030_30); // 'F','0','0','0','0'
            end
            if (beat_idx < 3'd5) begin
                assert (!tx_tlast && tx_tkeep == 8'hFF);
            end else begin
                assert (tx_tlast && tx_tkeep == 8'hFE);
                assert (tx_tdata[23:0] == 24'd0); // Appendage Length 0 + unused low lane
            end
        end
        if (!rst) begin
            cover (tx_valid && tx_tlast && tx_ready);
            cover (tx_valid && tx_tlast && tx_ready && tx_user_ref == 32'd2);
        end
    end
endmodule
