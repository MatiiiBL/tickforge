// L1 Order Book Imbalance strategy (docs/architecture.md 4.8).
// Deterministic integer cross-multiply; simulation only, no profit claims.
//
// Three-stage registered pipeline (3 cycles latency, 1 update/cycle II):
//   S1: latch relevant fields of bk_upd, compute spread, depth, diff, buy/sell.
//   S2: integer cross-multiply (diff * imb_den, total * imb_num) into registers.
//   S3: compare products, edge detect, per-symbol cooldown check, and register ord_req.
module tf_strategy #(
    parameter int NUM_SYMBOLS = tf_types_pkg::TF_NUM_SYMBOLS
) (
    input  logic                          clk,
    input  logic                          rst,
    input  logic [31:0]                   cycle_cnt,

    input  logic                          cfg_strat_en,
    input  logic                          cfg_halt_on_degraded,
    input  logic                          cfg_eval_on_any,
    input  logic                          cfg_edge_only,
    input  logic                          cfg_aggressive,
    input  logic [7:0]                    cfg_imb_num,
    input  logic [7:0]                    cfg_imb_den,
    input  logic [31:0]                   cfg_min_depth,
    input  logic [31:0]                   cfg_max_spread,
    input  logic [31:0]                   cfg_order_qty,
    input  logic [31:0]                   cfg_cooldown_cycles,

    input  logic                          bk_valid,
    output logic                          bk_ready,
    input  tf_types_pkg::tf_book_update_t bk_upd,

    output logic                          ord_valid,
    input  logic                          ord_ready,
    output tf_types_pkg::tf_order_req_t   ord_req,

    output logic [31:0]                   stat_eval_cnt,
    output logic [31:0]                   stat_buy_sig_cnt,
    output logic [31:0]                   stat_sell_sig_cnt,
    output logic [31:0]                   stat_cooldown_skip_cnt
);
    localparam int SYM_W = tf_types_pkg::TF_SYM_W;

    function automatic logic [31:0] sat_inc(input logic [31:0] cnt, input logic en);
        sat_inc = (en && (cnt != 32'hFFFF_FFFF)) ? cnt + 32'd1 : cnt;
    endfunction

    // -------------------------------------------------------------------------
    // Stage 1: capture L1 snapshot & precompute arithmetic operands
    // -------------------------------------------------------------------------
    logic             s1_valid_q;
    logic [SYM_W-1:0] s1_sym_q;
    logic [63:0]      s1_stock_q;
    logic             s1_cond_ok_q;     // valid non-crossed book, spread/depth/halt/degraded OK
    logic             s1_qty_ne_q;
    logic             s1_buy_q;
    logic [31:0]      s1_bid_px_q;
    logic [31:0]      s1_ask_px_q;
    logic [31:0]      s1_diff_q;
    logic [32:0]      s1_total_q;
    logic [63:0]      s1_seq_q;
    logic [31:0]      s1_rx_ts_q;

    // Stage 2: registered multiply products
    logic             s2_valid_q;
    logic [SYM_W-1:0] s2_sym_q;
    logic [63:0]      s2_stock_q;
    logic             s2_cond_ok_q;
    logic             s2_qty_ne_q;
    logic             s2_buy_q;
    logic [31:0]      s2_bid_px_q;
    logic [31:0]      s2_ask_px_q;
    logic [40:0]      s2_lhs_q;
    logic [40:0]      s2_rhs_q;
    logic [63:0]      s2_seq_q;
    logic [31:0]      s2_rx_ts_q;

    // Stage 3 output register
    logic                        s3_valid_q;
    tf_types_pkg::tf_order_req_t s3_req_q;

    // Per-symbol edge and cooldown state (updated in Stage 3).
    // cd_left_q counts down cycles remaining since last fire (exact for constant cfg_cooldown_cycles
    // and immune to 2^32 cycle_cnt wraparound), keeping the 32b sub+cmp off the critical path.
    logic [NUM_SYMBOLS-1:0]       last_sig_valid_q;
    logic [NUM_SYMBOLS-1:0]       last_sig_side_q;
    logic [NUM_SYMBOLS-1:0][31:0] cd_left_q;
    logic [NUM_SYMBOLS-1:0]       cd_active_q; // registered (cd_left_q != 0) keeps 32b OR off S3 path

    logic s3_ready, s2_ready, s1_ready, bk_take, s1_eval_en;
    assign s3_ready   = !s3_valid_q || ord_ready;
    assign s2_ready   = !s2_valid_q || s3_ready;
    assign s1_ready   = !s1_valid_q || s2_ready;
    assign bk_ready   = s1_ready;
    assign bk_take    = bk_valid && bk_ready;
    assign s1_eval_en = cfg_strat_en && (bk_upd.bbo_changed || cfg_eval_on_any);

    logic [31:0] in_bid_px, in_ask_px, in_bid_qty, in_ask_qty;
    logic [32:0] in_total;
    logic        in_buy, in_book_ok, in_cond_ok;

    assign in_bid_px  = bk_upd.bid_price[0];
    assign in_ask_px  = bk_upd.ask_price[0];
    assign in_bid_qty = bk_upd.bid_qty[0];
    assign in_ask_qty = bk_upd.ask_qty[0];
    assign in_total   = {1'b0, in_bid_qty} + {1'b0, in_ask_qty};
    assign in_buy     = (in_bid_qty > in_ask_qty);
    assign in_book_ok = bk_upd.bid_valid[0] && bk_upd.ask_valid[0] && (in_ask_px > in_bid_px);
    assign in_cond_ok = !bk_upd.sym_halted
                     && !(cfg_halt_on_degraded && bk_upd.book_degraded)
                     && in_book_ok
                     && ((in_ask_px - in_bid_px) <= cfg_max_spread)
                     && (in_total >= {1'b0, cfg_min_depth});

    always_ff @(posedge clk) begin
        if (rst) begin
            s1_valid_q   <= 1'b0;
            s1_sym_q     <= '0;
            s1_stock_q   <= 64'd0;
            s1_cond_ok_q <= 1'b0;
            s1_qty_ne_q  <= 1'b0;
            s1_buy_q     <= 1'b0;
            s1_bid_px_q  <= 32'd0;
            s1_ask_px_q  <= 32'd0;
            s1_diff_q    <= 32'd0;
            s1_total_q   <= 33'd0;
            s1_seq_q     <= 64'd0;
            s1_rx_ts_q   <= 32'd0;
        end else if (s1_ready) begin
            s1_valid_q   <= bk_take && s1_eval_en;
            s1_sym_q     <= bk_upd.sym_idx;
            s1_stock_q   <= bk_upd.stock_symbol;
            s1_cond_ok_q <= in_cond_ok;
            s1_qty_ne_q  <= (in_bid_qty != in_ask_qty);
            s1_buy_q     <= in_buy;
            s1_bid_px_q  <= in_bid_px;
            s1_ask_px_q  <= in_ask_px;
            s1_diff_q    <= in_buy ? (in_bid_qty - in_ask_qty) : (in_ask_qty - in_bid_qty);
            s1_total_q   <= in_total;
            s1_seq_q     <= bk_upd.seq;
            s1_rx_ts_q   <= bk_upd.rx_ts;
        end
    end

    // -------------------------------------------------------------------------
    // Stage 2: integer cross-multiply (registered to break DSP -> comparator path)
    // -------------------------------------------------------------------------
    logic [40:0] lhs_prod, rhs_prod;
    assign lhs_prod = {9'd0, s1_diff_q} * {33'd0, cfg_imb_den};
    assign rhs_prod = {8'd0, s1_total_q} * {33'd0, cfg_imb_num};

    always_ff @(posedge clk) begin
        if (rst) begin
            s2_valid_q   <= 1'b0;
            s2_sym_q     <= '0;
            s2_stock_q   <= 64'd0;
            s2_cond_ok_q <= 1'b0;
            s2_qty_ne_q  <= 1'b0;
            s2_buy_q     <= 1'b0;
            s2_bid_px_q  <= 32'd0;
            s2_ask_px_q  <= 32'd0;
            s2_lhs_q     <= 41'd0;
            s2_rhs_q     <= 41'd0;
            s2_seq_q     <= 64'd0;
            s2_rx_ts_q   <= 32'd0;
        end else if (s2_ready) begin
            s2_valid_q   <= s1_valid_q;
            s2_sym_q     <= s1_sym_q;
            s2_stock_q   <= s1_stock_q;
            s2_cond_ok_q <= s1_cond_ok_q;
            s2_qty_ne_q  <= s1_qty_ne_q;
            s2_buy_q     <= s1_buy_q;
            s2_bid_px_q  <= s1_bid_px_q;
            s2_ask_px_q  <= s1_ask_px_q;
            s2_lhs_q     <= lhs_prod;
            s2_rhs_q     <= rhs_prod;
            s2_seq_q     <= s1_seq_q;
            s2_rx_ts_q   <= s1_rx_ts_q;
        end
    end

    // -------------------------------------------------------------------------
    // Stage 3: compare products, edge detect, cooldown, emit
    // -------------------------------------------------------------------------
    logic        imb_hit, sig_valid, sig_side;
    logic        is_edge, cd_blocked, do_fire;
    logic        s3_step;

    assign imb_hit    = (s2_lhs_q >= s2_rhs_q);
    assign sig_valid  = s2_cond_ok_q && s2_qty_ne_q && imb_hit;
    assign sig_side   = s2_buy_q ? tf_types_pkg::TF_SIDE_BUY : tf_types_pkg::TF_SIDE_SELL;

    assign s3_step    = s2_valid_q && s3_ready;
    assign is_edge    = !last_sig_valid_q[s2_sym_q] || (last_sig_side_q[s2_sym_q] != sig_side);
    assign cd_blocked = (cfg_cooldown_cycles != 32'd0) && cd_active_q[s2_sym_q];
    assign do_fire    = s3_step && sig_valid && (!cfg_edge_only || is_edge) && !cd_blocked;

    always_ff @(posedge clk) begin
        if (rst) begin
            s3_valid_q        <= 1'b0;
            s3_req_q          <= '0;
            last_sig_valid_q  <= '0;
            last_sig_side_q   <= '0;
            cd_left_q         <= '0;
            cd_active_q       <= '0;
            stat_eval_cnt          <= 32'd0;
            stat_buy_sig_cnt       <= 32'd0;
            stat_sell_sig_cnt      <= 32'd0;
            stat_cooldown_skip_cnt <= 32'd0;
        end else begin
            for (int i = 0; i < NUM_SYMBOLS; i++) begin
                if (cd_left_q[i] != 32'd0) begin
                    cd_left_q[i]   <= cd_left_q[i] - 32'd1;
                    cd_active_q[i] <= (cd_left_q[i] > 32'd1);
                end
            end

            if (s3_ready) begin
                s3_valid_q <= do_fire;
                if (do_fire) begin
                    s3_req_q.sym_idx      <= s2_sym_q;
                    s3_req_q.stock_symbol <= s2_stock_q;
                    s3_req_q.side         <= sig_side;
                    s3_req_q.qty          <= cfg_order_qty;
                    s3_req_q.price        <= (s2_buy_q == cfg_aggressive) ? s2_ask_px_q : s2_bid_px_q;
                    s3_req_q.seq          <= s2_seq_q;
                    s3_req_q.rx_ts        <= s2_rx_ts_q;
                end
            end

            if (s3_step) begin
                last_sig_valid_q[s2_sym_q] <= sig_valid;
                if (sig_valid) last_sig_side_q[s2_sym_q] <= sig_side;

                if (do_fire && (cfg_cooldown_cycles > 32'd1)) begin
                    cd_left_q[s2_sym_q]   <= cfg_cooldown_cycles - 32'd1;
                    cd_active_q[s2_sym_q] <= 1'b1;
                end
            end

            stat_eval_cnt          <= sat_inc(stat_eval_cnt, s3_step);
            stat_buy_sig_cnt       <= sat_inc(stat_buy_sig_cnt, do_fire && s2_buy_q);
            stat_sell_sig_cnt      <= sat_inc(stat_sell_sig_cnt, do_fire && !s2_buy_q);
            stat_cooldown_skip_cnt <= sat_inc(stat_cooldown_skip_cnt,
                                              s3_step && sig_valid && (!cfg_edge_only || is_edge) && cd_blocked);
        end
    end

    assign ord_valid = s3_valid_q;
    assign ord_req   = s3_req_q;

    // Non-L1 fields and unused metadata (cycle_cnt kept in interface for top compatibility)
    wire _unused_ok = &{1'b0, cycle_cnt, bk_upd.msg_type, bk_upd.top5_changed,
                        bk_upd.bid_valid[tf_types_pkg::TF_TOP_K-1:1],
                        bk_upd.ask_valid[tf_types_pkg::TF_TOP_K-1:1],
                        bk_upd.bid_price[tf_types_pkg::TF_TOP_K-1:1],
                        bk_upd.ask_price[tf_types_pkg::TF_TOP_K-1:1],
                        bk_upd.bid_qty[tf_types_pkg::TF_TOP_K-1:1],
                        bk_upd.ask_qty[tf_types_pkg::TF_TOP_K-1:1],
                        bk_upd.bid_cnt, bk_upd.ask_cnt};

endmodule
