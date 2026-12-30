// Pre-trade risk gate (docs/architecture.md 4.9).
// Enforces 5 hard checks: kill switch (latched), order size, per-symbol signed position,
// per-symbol price band + OUCH 5.0 max price, and sliding-window order rate.
//
// Two-stage registered pipeline (2 cycles latency, 1 order/cycle II):
//   S1: capture incoming order request and precompute static size/price checks.
//   S2: atomically check kill switch, position limit against live pos_q, and sliding
//       rate window against live rate_ts_q/rate_valid_q; commit pos_q/rate_ts_q only
//       when the order passes and enters pass_valid_q.
//
// Expiration of rate-window slots runs every cycle using unsigned modular subtraction
// (cycle_cnt - ts >= cfg_rate_window_cycles), so slots stay expired even past 2^32 wrap.
module tf_risk_check #(
    parameter int NUM_SYMBOLS = tf_types_pkg::TF_NUM_SYMBOLS,
    parameter int RATE_SLOTS  = 16
) (
    input  logic                                            clk,
    input  logic                                            rst,
    input  logic [31:0]                                     cycle_cnt,

    input  logic                                            cfg_kill_switch,
    input  logic                                            cfg_kill_clear,
    input  logic [31:0]                                     cfg_max_order_qty,
    input  logic [31:0]                                     cfg_max_pos,
    input  logic [NUM_SYMBOLS-1:0][31:0]                    cfg_price_min,
    input  logic [NUM_SYMBOLS-1:0][31:0]                    cfg_price_max,
    input  logic                                            cfg_rate_en,
    input  logic [$clog2(RATE_SLOTS+1)-1:0]                 cfg_max_orders_per_win,
    input  logic [31:0]                                     cfg_rate_window_cycles,

    input  logic                                            ord_valid,
    output logic                                            ord_ready,
    input  tf_types_pkg::tf_order_req_t                     ord_req,

    output logic                                            pass_valid,
    input  logic                                            pass_ready,
    output tf_types_pkg::tf_order_req_t                     pass_req,

    output logic                                            rej_valid,
    output logic [4:0]                                      rej_reason,
    output logic [63:0]                                     rej_seq,
    output logic [tf_types_pkg::TF_SYM_W-1:0]               rej_sym,

    output logic                                            kill_latched,
    output logic [NUM_SYMBOLS-1:0][31:0]                    pos,

    output logic [31:0]                                     stat_pass_cnt,
    output logic [31:0]                                     stat_reject_cnt,
    output logic [31:0]                                     stat_rej_kill_cnt,
    output logic [31:0]                                     stat_rej_size_cnt,
    output logic [31:0]                                     stat_rej_pos_cnt,
    output logic [31:0]                                     stat_rej_price_cnt,
    output logic [31:0]                                     stat_rej_rate_cnt
);
    localparam int SYM_W  = tf_types_pkg::TF_SYM_W;
    localparam int RATE_W = $clog2(RATE_SLOTS + 1);
    localparam int RPTR_W = (RATE_SLOTS > 1) ? $clog2(RATE_SLOTS) : 1;

    localparam logic signed [34:0] MAX_I32 =  35'sd2147483647;
    localparam logic signed [34:0] MIN_I32 = -35'sd2147483648;

    function automatic logic [31:0] sat_inc(input logic [31:0] cnt, input logic en);
        sat_inc = (en && (cnt != 32'hFFFF_FFFF)) ? cnt + 32'd1 : cnt;
    endfunction

    // -------------------------------------------------------------------------
    // Stage 1: input register + size/price pre-checks
    // -------------------------------------------------------------------------
    logic                        s1_valid_q;
    tf_types_pkg::tf_order_req_t s1_req_q;
    logic                        s1_rej_size_q;
    logic                        s1_rej_price_q;

    // Stage 2 output register
    logic                        s2_valid_q;
    tf_types_pkg::tf_order_req_t s2_req_q;

    // Live state updated atomically at S2 commit
    logic                                    kill_latched_q;
    logic signed [NUM_SYMBOLS-1:0][31:0]     pos_q;
    logic [RATE_SLOTS-1:0]                   rate_valid_q;
    logic [RATE_SLOTS-1:0][31:0]             rate_ts_q;
    logic [RPTR_W-1:0]                       rate_ptr_q;

    logic s2_ready, s1_ready, ord_take;
    assign s2_ready  = !s2_valid_q || pass_ready;
    assign s1_ready  = !s1_valid_q || s2_ready;
    assign ord_ready = s1_ready;
    assign ord_take  = ord_valid && ord_ready;

    logic in_rej_size, in_rej_price;
    assign in_rej_size = (ord_req.qty == 32'd0)
                      || (ord_req.qty > cfg_max_order_qty)
                      || (ord_req.qty > tf_types_pkg::TF_OUCH_MAX_QTY);
    assign in_rej_price = (ord_req.price == 32'd0)
                       || (ord_req.price > tf_types_pkg::TF_OUCH_MAX_PX)
                       || (ord_req.price < cfg_price_min[ord_req.sym_idx])
                       || (ord_req.price > cfg_price_max[ord_req.sym_idx]);

    always_ff @(posedge clk) begin
        if (rst) begin
            s1_valid_q     <= 1'b0;
            s1_req_q       <= '0;
            s1_rej_size_q  <= 1'b0;
            s1_rej_price_q <= 1'b0;
        end else if (s1_ready) begin
            s1_valid_q     <= ord_take;
            s1_req_q       <= ord_req;
            s1_rej_size_q  <= in_rej_size;
            s1_rej_price_q <= in_rej_price;
        end
    end

    // -------------------------------------------------------------------------
    // Stage 2: kill, position, and sliding-window rate checks + atomic commit
    // -------------------------------------------------------------------------
    logic [RATE_SLOTS-1:0] rate_active;
    logic [RATE_W-1:0]     rate_cnt;
    always_comb begin
        rate_cnt = '0;
        for (int i = 0; i < RATE_SLOTS; i++) begin
            rate_active[i] = rate_valid_q[i] && ((cycle_cnt - rate_ts_q[i]) < cfg_rate_window_cycles);
            rate_cnt       = rate_cnt + {{(RATE_W-1){1'b0}}, rate_active[i]};
        end
    end

    logic signed [31:0] cur_pos;
    logic signed [34:0] pos_ext, qty_ext, lim_ext, next_pos;
    assign cur_pos  = pos_q[s1_req_q.sym_idx];
    assign pos_ext  = {{3{cur_pos[31]}}, cur_pos};
    assign qty_ext  = {3'b000, s1_req_q.qty};
    assign lim_ext  = {3'b000, cfg_max_pos};
    assign next_pos = s1_req_q.side ? (pos_ext - qty_ext) : (pos_ext + qty_ext);

    logic r_kill, r_size, r_pos, r_price, r_rate;
    logic [4:0] reason;
    logic       s2_step, do_pass, do_rej;

    assign r_kill  = cfg_kill_switch || kill_latched_q;
    assign r_size  = s1_rej_size_q;
    assign r_pos   = (next_pos > lim_ext) || (next_pos < -lim_ext)
                  || (next_pos > MAX_I32) || (next_pos < MIN_I32);
    assign r_price = s1_rej_price_q;
    assign r_rate  = cfg_rate_en && ((cfg_max_orders_per_win == '0) || (rate_cnt >= cfg_max_orders_per_win));

    assign reason[tf_types_pkg::TF_REJ_KILL_BIT]  = r_kill;
    assign reason[tf_types_pkg::TF_REJ_SIZE_BIT]  = r_size;
    assign reason[tf_types_pkg::TF_REJ_POS_BIT]   = r_pos;
    assign reason[tf_types_pkg::TF_REJ_PRICE_BIT] = r_price;
    assign reason[tf_types_pkg::TF_REJ_RATE_BIT]  = r_rate;

    assign s2_step = s1_valid_q && s2_ready;
    assign do_pass = s2_step && (reason == 5'd0);
    assign do_rej  = s2_step && (reason != 5'd0);

    always_ff @(posedge clk) begin
        if (rst) begin
            s2_valid_q         <= 1'b0;
            s2_req_q           <= '0;
            rej_valid          <= 1'b0;
            rej_reason         <= 5'd0;
            rej_seq            <= 64'd0;
            rej_sym            <= '0;
            kill_latched_q     <= 1'b0;
            pos_q              <= '0;
            rate_valid_q       <= '0;
            rate_ts_q          <= '0;
            rate_ptr_q         <= '0;
            stat_pass_cnt      <= 32'd0;
            stat_reject_cnt    <= 32'd0;
            stat_rej_kill_cnt  <= 32'd0;
            stat_rej_size_cnt  <= 32'd0;
            stat_rej_pos_cnt   <= 32'd0;
            stat_rej_price_cnt <= 32'd0;
            stat_rej_rate_cnt  <= 32'd0;
        end else begin
            // Kill latch: active-high external kill wins over clear.
            if (cfg_kill_switch)     kill_latched_q <= 1'b1;
            else if (cfg_kill_clear) kill_latched_q <= 1'b0;

            if (s2_ready) begin
                s2_valid_q <= do_pass;
                if (do_pass) s2_req_q <= s1_req_q;
            end

            rej_valid <= do_rej;
            if (do_rej) begin
                rej_reason <= reason;
                rej_seq    <= s1_req_q.seq;
                rej_sym    <= s1_req_q.sym_idx;
            end

            // Expire stale slots every cycle so 32-bit cycle_cnt wrap cannot reactivate them.
            rate_valid_q <= rate_active;
            if (do_pass) begin
                pos_q[s1_req_q.sym_idx] <= next_pos[31:0];
                rate_valid_q[rate_ptr_q] <= 1'b1;
                rate_ts_q[rate_ptr_q]    <= cycle_cnt;
                rate_ptr_q               <= (rate_ptr_q == RPTR_W'(RATE_SLOTS - 1)) ? '0 : rate_ptr_q + RPTR_W'(1);
            end

            stat_pass_cnt      <= sat_inc(stat_pass_cnt, do_pass);
            stat_reject_cnt    <= sat_inc(stat_reject_cnt, do_rej);
            stat_rej_kill_cnt  <= sat_inc(stat_rej_kill_cnt, do_rej && r_kill);
            stat_rej_size_cnt  <= sat_inc(stat_rej_size_cnt, do_rej && r_size);
            stat_rej_pos_cnt   <= sat_inc(stat_rej_pos_cnt, do_rej && r_pos);
            stat_rej_price_cnt <= sat_inc(stat_rej_price_cnt, do_rej && r_price);
            stat_rej_rate_cnt  <= sat_inc(stat_rej_rate_cnt, do_rej && r_rate);
        end
    end

    assign pass_valid   = s2_valid_q;
    assign pass_req     = s2_req_q;
    assign kill_latched = kill_latched_q;
    assign pos          = pos_q;

endmodule
