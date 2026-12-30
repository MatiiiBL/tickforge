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
// Expiration uses a monotonic FIFO ring of emission timestamps: because at most one order
// commits per cycle, entries are strictly ordered oldest-to-newest, so only head_q needs to
// be checked against (cycle_cnt - ts >= cfg_rate_window_cycles). This eliminates 15 32-bit
// subtractors and the 16-input popcount adder chain while staying exact for any fixed window.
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
    logic signed [31:0]          s1_pos_q;      // pre-read pos_q[ord_req.sym_idx]
    logic                        s1_fwd_q;      // 1 if S2 committed same sym on the edge S1 loaded
    logic signed [31:0]          prev_pos_q;    // unconditional latch of S2 next_pos[31:0]

    // Stage 2 output register
    logic                        s2_valid_q;
    tf_types_pkg::tf_order_req_t s2_req_q;

    // Live state updated atomically at S2 commit
    logic                                    kill_latched_q;
    logic signed [NUM_SYMBOLS-1:0][31:0]     pos_q;
    logic [RATE_SLOTS-1:0][31:0]             rate_ts_q;
    logic [31:0]                             rate_head_ts_q; // cached oldest timestamp (avoids mux on sub path)
    logic [RPTR_W-1:0]                       rate_head_q;
    logic [RPTR_W-1:0]                       rate_tail_q;
    logic [RATE_W-1:0]                       rate_cnt_q;

    logic s2_ready, s1_ready, ord_take;
    logic s2_step, do_pass, do_rej;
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
            s1_pos_q       <= 32'sd0;
            s1_fwd_q       <= 1'b0;
        end else if (s1_ready) begin
            s1_valid_q     <= ord_take;
            s1_req_q       <= ord_req;
            s1_rej_size_q  <= in_rej_size;
            s1_rej_price_q <= in_rej_price;
            s1_pos_q       <= pos_q[ord_req.sym_idx];
            s1_fwd_q       <= do_pass && (s1_req_q.sym_idx == ord_req.sym_idx);
        end
    end

    // -------------------------------------------------------------------------
    // Stage 2: kill, position, and O(1) FIFO-head sliding-window rate check + atomic commit
    // -------------------------------------------------------------------------
    localparam logic [RPTR_W-1:0] LAST_RPTR = RPTR_W'(RATE_SLOTS - 1);
    logic              win_nonzero, oldest_expired;
    logic [RATE_W-1:0] eff_rate_cnt;
    logic [RPTR_W-1:0] next_head;
    assign win_nonzero    = (cfg_rate_window_cycles != 32'd0);
    assign next_head      = (rate_head_q == LAST_RPTR) ? '0 : rate_head_q + RPTR_W'(1);
    assign oldest_expired = win_nonzero && (rate_cnt_q != '0)
                         && ((cycle_cnt - rate_head_ts_q) >= cfg_rate_window_cycles);
    assign eff_rate_cnt   = !win_nonzero ? '0
                          : (oldest_expired ? (rate_cnt_q - RATE_W'(1)) : rate_cnt_q);

    // Signed 32-bit position stays within [-eff_max_pos, +eff_max_pos], where eff_max_pos <= 2^31-1.
    // Covers both cfg_max_pos and signed int32 bounds using two comparators instead of four.
    logic [31:0]        eff_max_pos;
    logic signed [31:0] cur_pos;
    logic signed [34:0] pos_ext, qty_ext, lim_ext, next_pos;
    assign eff_max_pos = cfg_max_pos[31] ? 32'h7FFF_FFFF : cfg_max_pos;
    assign cur_pos     = s1_fwd_q ? prev_pos_q : s1_pos_q;
    assign pos_ext     = {{3{cur_pos[31]}}, cur_pos};
    assign qty_ext     = {3'b000, s1_req_q.qty};
    assign lim_ext     = {3'b000, eff_max_pos};
    assign next_pos    = s1_req_q.side ? (pos_ext - qty_ext) : (pos_ext + qty_ext);

    logic r_kill, r_size, r_pos, r_price, r_rate;
    logic [4:0] reason;
    logic       rate_push, rate_pop;

    assign r_kill    = cfg_kill_switch || kill_latched_q;
    assign r_size    = s1_rej_size_q;
    assign r_pos     = (next_pos > lim_ext) || (next_pos < -lim_ext);
    assign r_price   = s1_rej_price_q;
    assign r_rate    = cfg_rate_en
                     && (!win_nonzero || (cfg_max_orders_per_win == '0) || (eff_rate_cnt >= cfg_max_orders_per_win));

    assign reason[tf_types_pkg::TF_REJ_KILL_BIT]  = r_kill;
    assign reason[tf_types_pkg::TF_REJ_SIZE_BIT]  = r_size;
    assign reason[tf_types_pkg::TF_REJ_POS_BIT]   = r_pos;
    assign reason[tf_types_pkg::TF_REJ_PRICE_BIT] = r_price;
    assign reason[tf_types_pkg::TF_REJ_RATE_BIT]  = r_rate;

    assign s2_step   = s1_valid_q && s2_ready;
    assign do_pass   = s2_step && (reason == 5'd0);
    assign do_rej    = s2_step && (reason != 5'd0);
    // Track newest RATE_SLOTS timestamps even when cfg_rate_en == 0 (overwrite oldest on full ring).
    logic rate_overwrite;
    assign rate_push      = do_pass && win_nonzero;
    assign rate_overwrite = rate_push && !oldest_expired && (rate_cnt_q == RATE_W'(RATE_SLOTS));
    assign rate_pop       = oldest_expired || rate_overwrite;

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
            prev_pos_q         <= 32'sd0;
            rate_ts_q          <= '0;
            rate_head_ts_q     <= 32'd0;
            rate_head_q        <= '0;
            rate_tail_q        <= '0;
            rate_cnt_q         <= '0;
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

            if (s2_ready) prev_pos_q <= next_pos[31:0];
            if (do_pass) pos_q[s1_req_q.sym_idx] <= next_pos[31:0];

            if (!win_nonzero) begin
                rate_head_q <= '0;
                rate_tail_q <= '0;
                rate_cnt_q  <= '0;
            end else begin
                // Write cycle_cnt into the free tail slot unconditionally (tail_q only advances on
                // rate_push), keeping do_pass off the 16*32b data-enable fanout!
                rate_ts_q[rate_tail_q] <= cycle_cnt;
                if (rate_pop) begin
                    rate_head_q <= next_head;
                    if (rate_push && (rate_cnt_q == RATE_W'(1))) begin
                        rate_head_ts_q <= cycle_cnt;
                    end else begin
                        rate_head_ts_q <= rate_ts_q[next_head];
                    end
                end else if (rate_push && (rate_cnt_q == '0)) begin
                    rate_head_ts_q <= cycle_cnt;
                end
                if (rate_push) begin
                    rate_tail_q <= (rate_tail_q == LAST_RPTR) ? '0 : rate_tail_q + RPTR_W'(1);
                end
                case ({rate_push, rate_pop})
                    2'b10:   rate_cnt_q <= rate_cnt_q + RATE_W'(1);
                    2'b01:   rate_cnt_q <= rate_cnt_q - RATE_W'(1);
                    default: rate_cnt_q <= rate_cnt_q;
                endcase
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
