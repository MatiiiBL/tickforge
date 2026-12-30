// Formal harness for tf_risk_check:
// Proves reset rule, valid/ready stability, kill-switch latching & blocking,
// order size limit, per-symbol signed position bound [-cfg_max_pos, +cfg_max_pos],
// price band + OUCH max price, and sliding-window rate limit.
// Uses NUM_SYMBOLS=2, RATE_SLOTS=4 for fast exhaustive SMT solving.
module risk_formal (
    input logic                         clk,
    input logic                         rst,
    input logic                         cfg_kill_switch,
    input logic                         cfg_kill_clear,
    input logic [31:0]                  cfg_max_order_qty,
    input logic [31:0]                  cfg_max_pos,
    input logic [1:0][31:0]             cfg_price_min,
    input logic [1:0][31:0]             cfg_price_max,
    input logic                         cfg_rate_en,
    input logic [2:0]                   cfg_max_orders_per_win,
    input logic [31:0]                  cfg_rate_window_cycles,
    input logic                         ord_valid,
    input tf_types_pkg::tf_order_req_t  ord_req,
    input logic                         pass_ready
);
    localparam int NS = 2;
    localparam int RS = 4;

    // Free-running cycle counter matching tickforge_top.
    logic [31:0] cycle_cnt;
    always_ff @(posedge clk) begin
        if (rst) cycle_cnt <= 32'd0;
        else     cycle_cnt <= cycle_cnt + 32'd1;
    end

    logic                        ord_ready, pass_valid, rej_valid, kill_latched;
    tf_types_pkg::tf_order_req_t pass_req;
    logic [4:0]                  rej_reason;
    logic [63:0]                 rej_seq;
    logic [2:0]                  rej_sym;
    logic [NS-1:0][31:0]         pos;
    logic [31:0]                 stat_pass_cnt, stat_reject_cnt;
    logic [31:0]                 stat_rej_kill_cnt, stat_rej_size_cnt;
    logic [31:0]                 stat_rej_pos_cnt, stat_rej_price_cnt, stat_rej_rate_cnt;

    tf_risk_check #(
        .NUM_SYMBOLS (NS),
        .RATE_SLOTS  (RS)
    ) dut (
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
        .kill_latched           (kill_latched),
        .pos                    (pos),
        .stat_pass_cnt          (stat_pass_cnt),
        .stat_reject_cnt        (stat_reject_cnt),
        .stat_rej_kill_cnt      (stat_rej_kill_cnt),
        .stat_rej_size_cnt      (stat_rej_size_cnt),
        .stat_rej_pos_cnt       (stat_rej_pos_cnt),
        .stat_rej_price_cnt     (stat_rej_price_cnt),
        .stat_rej_rate_cnt      (stat_rej_rate_cnt)
    );

    logic f_past_valid = 1'b0;
    always_ff @(posedge clk) f_past_valid <= 1'b1;

    // Static configuration during a session; valid symbol index (< NS).
    always_comb begin
        if (!f_past_valid) assume (rst);
        assume (ord_req.sym_idx < 3'(NS));
        assume (cfg_max_orders_per_win <= 3'(RS));
        assume (cfg_rate_window_cycles < 32'h8000_0000);
    end
    always_ff @(posedge clk) begin
        if (f_past_valid && !rst) begin
            assume ($stable(cfg_max_order_qty));
            assume ($stable(cfg_max_pos));
            assume ($stable(cfg_price_min));
            assume ($stable(cfg_price_max));
            assume ($stable(cfg_rate_en));
            assume ($stable(cfg_max_orders_per_win));
            assume ($stable(cfg_rate_window_cycles));
        end
    end

    // Track every committed pass cycle to prove the sliding-window rate limit externally.
    logic        past_rst, past_pv, past_pr;
    logic [31:0] past_cyc;
    always_ff @(posedge clk) begin
        past_rst <= rst;
        past_pv  <= pass_valid;
        past_pr  <= pass_ready;
        past_cyc <= cycle_cnt;
    end

    logic new_pass;
    assign new_pass = f_past_valid && !past_rst && !rst &&
                      (pass_valid && (!past_pv || past_pr));

    logic [RS-1:0]       hist_v;
    logic [RS-1:0][31:0] hist_ts;
    logic [1:0]          hist_ptr;

    always_ff @(posedge clk) begin
        if (rst) begin
            hist_v   <= '0;
            hist_ts  <= '0;
            hist_ptr <= 2'd0;
        end else if (new_pass) begin
            hist_v[hist_ptr]  <= 1'b1;
            hist_ts[hist_ptr] <= past_cyc;
            hist_ptr          <= hist_ptr + 2'd1;
        end
    end

    // External window count as of the cycle the order was committed (past_cyc).
    logic [2:0] prev_in_win;
    always_comb begin
        prev_in_win = 3'd0;
        for (int i = 0; i < RS; i++) begin
            if (hist_v[i] && ((past_cyc - hist_ts[i]) < cfg_rate_window_cycles)) begin
                prev_in_win = prev_in_win + 3'd1;
            end
        end
    end

    logic signed [34:0] pos0_ext, pos1_ext, lim_ext;
    assign pos0_ext = {{3{pos[0][31]}}, pos[0]};
    assign pos1_ext = {{3{pos[1][31]}}, pos[1]};
    assign lim_ext  = {3'b000, cfg_max_pos[31] ? 32'h7FFF_FFFF : cfg_max_pos};

    always_ff @(posedge clk) begin
        if (f_past_valid && $past(rst)) begin
            assert (!pass_valid);
            assert (!rej_valid);
            assert (!kill_latched);
            assert (pos[0] == 32'd0 && pos[1] == 32'd0);
        end

        if (f_past_valid && !$past(rst) && !rst) begin
            // Handshake stability rule
            if ($past(pass_valid && !pass_ready)) begin
                assert (pass_valid);
                assert (pass_req == $past(pass_req));
            end

            // Kill switch latch priority: external kill always latches and wins over clear.
            if ($past(cfg_kill_switch)) assert (kill_latched);
            if ($past(!cfg_kill_switch && kill_latched && !cfg_kill_clear)) assert (kill_latched);
        end

        // Global invariant: signed positions stay strictly inside [-eff_max_pos, +eff_max_pos].
        if (!rst) begin
            assert (pos0_ext <= lim_ext && pos0_ext >= -lim_ext);
            assert (pos1_ext <= lim_ext && pos1_ext >= -lim_ext);
        end

        // Every newly committed pass_req must have passed all 5 hard checks on its commit cycle.
        if (new_pass) begin
            assert (!$past(cfg_kill_switch || kill_latched));
            assert (pass_req.qty > 32'd0);
            assert (pass_req.qty <= cfg_max_order_qty);
            assert (pass_req.qty <= tf_types_pkg::TF_OUCH_MAX_QTY);
            assert (pass_req.price > 32'd0);
            assert (pass_req.price <= tf_types_pkg::TF_OUCH_MAX_PX);
            assert (pass_req.price >= cfg_price_min[pass_req.sym_idx[0]]);
            assert (pass_req.price <= cfg_price_max[pass_req.sym_idx[0]]);
            if (cfg_rate_en) begin
                assert (cfg_rate_window_cycles != 32'd0);
                assert (cfg_max_orders_per_win != 3'd0);
                assert (prev_in_win < cfg_max_orders_per_win);
            end
        end

        if (!rst) begin
            cover (pass_valid);
            cover (rej_valid && rej_reason[tf_types_pkg::TF_REJ_KILL_BIT]);
            cover (rej_valid && rej_reason[tf_types_pkg::TF_REJ_SIZE_BIT]);
            cover (rej_valid && rej_reason[tf_types_pkg::TF_REJ_POS_BIT]);
            cover (rej_valid && rej_reason[tf_types_pkg::TF_REJ_PRICE_BIT]);
            cover (rej_valid && rej_reason[tf_types_pkg::TF_REJ_RATE_BIT]);
        end
    end

endmodule
