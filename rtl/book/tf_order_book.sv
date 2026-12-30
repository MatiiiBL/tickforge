// Tickforge order book: order-ID hash table + banked sorted price levels + Top-K mirror.
// Contract: docs/architecture.md section 4.7. Structs: rtl/include/tf_types_pkg.sv.
//
// One command is in flight at a time. Cycle 0 is the cmd_valid && cmd_ready cycle:
//
//   cycle      0       1      2      3        4      5..           last+1    last+2
//   CMD_ADD    accept  RD     CHK    LVL r0   LVL r1 ..            load upd  bk_valid
//   E/C/X/D/U  accept  RD     CHK    DEC      CMP    LVL r0 ..     load upd  bk_valid
//   CMD_SYS    accept  RD                                          load upd  bk_valid
//
//   LVL visits one row (LEVEL_BANKS ranks) per cycle and stops at the first row after
//   which nothing below can change. The next command is accepted in the "load upd" cycle.
//
//   (LEVEL_ROWS = 4)      accept -> bk_valid     accept -> next accept
//   CMD_SYS                      3                        2
//   miss / symbol mismatch       5                        4
//   CMD_ADD                      5 (row 0) .. 8           4 .. 7
//   E/C/X/D/U                    7 (row 0) .. 10          6 .. 9
//
// Level engine: a row streams through three stages (EBR read, compare, merge). The merge
// stage applies the removal and the insertion of one command in a single pass, so 'U' costs
// the same as 'D' and no half-replaced book ever exists, not even internally. For original
// rank i, rr[i] says "a level above i was removed" and ii[i] says "the new level goes at or
// above i"; an entry therefore moves by ii - rr, which is -1, 0 or +1 rank.
//
// The result is defined as "remove the old order completely, then insert the new one".
//
// RAM hazards: tf_ram_sdp must not read an address in the cycle it is written.
//   - Order table: writes happen in DEC and in the last LVL cycle; reads happen only in
//     cycles 0 and 1 of a command, and cycle 0 is never earlier than last LVL + 1.
//   - Level table: within a pass row r is read 3 cycles before it is written, and the pass
//     reads each row once. A new pass starts at the earliest one cycle after the last write.
//   - 'U' whose new reference hashes to the same set as the old one: the set is read again
//     before the old slot is freed, so excl_q masks the old way in the DEC compare.
//
// Counters, flags and book_degraded already include a command in the first cycle its bk_upd
// is valid (they may include later commands if bk_ready then stalls the update).
//
// Policy choices where the contract leaves room:
//   - Add checks, in order: zero shares, duplicate reference, bucket full.
//   - Zero-share Replace is a plain delete: it does not bump stat_zero_qty_cnt.
//   - Zero-share Exec/Cancel on a live order changes nothing and never counts a level miss.
//   - sym_idx >= NUM_SYMBOLS on Add (only possible with NUM_SYMBOLS < 8) is rejected as a
//     symbol mismatch instead of aliasing onto another symbol.
//   - An update is emitted for every command, including rejected ones and CMD_SYS.
//   - bbo_changed / top5_changed compare valid, price, qty and order count.
//
// Yosys' built-in frontend has no "import", hence the explicit tf_types_pkg:: scopes.
module tf_order_book #(
    parameter int NUM_SYMBOLS = 8,     // 1..8
    parameter int TOP_K       = 5,     // 1..5, unused bk_upd levels read as invalid
    parameter int ORDER_SETS  = 2048,  // power of 2, >= 2
    parameter int ORDER_WAYS  = 4,     // >= 1
    parameter int LEVEL_BANKS = 16,    // power of 2, >= 1
    parameter int LEVEL_ROWS  = 4      // power of 2, >= 1
) (
    input  logic                           clk,
    input  logic                           rst,

    input  logic                           cmd_valid,
    output logic                           cmd_ready,
    input  tf_types_pkg::tf_book_cmd_t     cmd_msg,

    output logic                           bk_valid,
    input  logic                           bk_ready,
    output tf_types_pkg::tf_book_update_t  bk_upd,

    output logic                           init_done,
    output logic                           book_degraded,

    output logic                           flag_table_full,
    output logic                           flag_dup_ref,
    output logic                           flag_order_miss,
    output logic                           flag_over_exec,
    output logic                           flag_sym_mismatch,
    output logic                           flag_level_overflow,

    output logic [31:0]                    stat_cmd_cnt,
    output logic [15:0]                    stat_live_orders,
    output logic [15:0]                    stat_peak_orders,
    output logic [31:0]                    stat_collision_cnt,
    output logic [31:0]                    stat_table_full_cnt,
    output logic [31:0]                    stat_dup_ref_cnt,
    output logic [31:0]                    stat_order_miss_cnt,
    output logic [31:0]                    stat_over_exec_cnt,
    output logic [31:0]                    stat_zero_qty_cnt,
    output logic [31:0]                    stat_sym_mismatch_cnt,
    output logic [31:0]                    stat_level_overflow_cnt,
    output logic [31:0]                    stat_level_evict_cnt,
    output logic [31:0]                    stat_level_miss_cnt,
    output logic [31:0]                    stat_qty_overflow_cnt,
    output logic [63:0]                    last_full_ref
);
    localparam int SYM_W     = tf_types_pkg::TF_SYM_W;
    localparam int OUT_K     = tf_types_pkg::TF_TOP_K;
    localparam int ORD_W     = tf_types_pkg::TF_ORD_SLOT_W;
    localparam int LVL_W     = tf_types_pkg::TF_LVL_SLOT_W;
    localparam int NB        = LEVEL_BANKS;
    localparam int LVL_ADDRS = NUM_SYMBOLS * 2 * LEVEL_ROWS;
    localparam int SET_AW    = $clog2(ORDER_SETS);
    localparam int LVL_AW    = $clog2(LVL_ADDRS);
    localparam int ROW_W     = (LEVEL_ROWS > 1) ? $clog2(LEVEL_ROWS) : 1;
    localparam int INIT_LEN  = (ORDER_SETS > LVL_ADDRS) ? ORDER_SETS : LVL_ADDRS;
    localparam int INIT_W    = $clog2(INIT_LEN);
    localparam logic [ROW_W-1:0] LAST_ROW = ROW_W'(LEVEL_ROWS - 1);

    generate
        if (NUM_SYMBOLS < 1 || NUM_SYMBOLS > (1 << SYM_W)) begin : gen_bad_num_symbols
            $error("tf_order_book: NUM_SYMBOLS must be 1..8");
        end
        if (TOP_K < 1 || TOP_K > OUT_K) begin : gen_bad_top_k
            $error("tf_order_book: TOP_K must be 1..5");
        end
        if (ORDER_SETS < 2 || (ORDER_SETS & (ORDER_SETS - 1)) != 0) begin : gen_bad_order_sets
            $error("tf_order_book: ORDER_SETS must be a power of 2, >= 2");
        end
        if (ORDER_WAYS < 1 || ORDER_SETS * ORDER_WAYS > 65535) begin : gen_bad_order_ways
            $error("tf_order_book: order_cnt and stat_live_orders hold at most 65535 orders");
        end
        if (LEVEL_BANKS < 1 || (LEVEL_BANKS & (LEVEL_BANKS - 1)) != 0) begin : gen_bad_level_banks
            $error("tf_order_book: LEVEL_BANKS must be a power of 2");
        end
        if (LEVEL_ROWS < 1 || (LEVEL_ROWS & (LEVEL_ROWS - 1)) != 0) begin : gen_bad_level_rows
            $error("tf_order_book: LEVEL_ROWS must be a power of 2");
        end
    endgenerate

    typedef enum logic [2:0] {
        S_INIT = 3'd0,  // clear sweep over both tables
        S_IDLE = 3'd1,  // cycle 0: accept, read the order set (Add: also level row 0)
        S_RD   = 3'd2,  // order set at the EBR output; 'U' reads the set of new_order_ref
        S_CHK  = 3'd3,  // tag compare on order_ref; not Add: read level row 0
        S_DEC  = 3'd4,  // reduce/free the old slot; 'U': tag compare on new_order_ref
        S_CMP  = 3'd5,  // level row 0 in the compare stage
        S_LVL  = 3'd6   // level row d_row in the merge stage; last cycle writes the new order
    } state_e;

    function automatic logic [LVL_AW-1:0] lvl_addr(
        input logic [SYM_W-1:0] sym, input logic side, input logic [ROW_W-1:0] row
    );
        lvl_addr = LVL_AW'((int'(sym) * 2 + int'(side)) * LEVEL_ROWS + int'(row));
    endfunction

    state_e state_q;
    logic   fin;       // last cycle of the current command

    // -------------------------------------------------------------------------
    // Command register and decode
    // -------------------------------------------------------------------------
    tf_types_pkg::tf_book_cmd_t cmd_q;
    logic                       out_pend_q;
    logic                       cmd_fire, cmd_in_add;
    logic                       is_add, is_red, is_rep, is_book;
    logic [NUM_SYMBOLS-1:0]     sym_sel;

    assign cmd_ready  = (state_q == S_IDLE) && !(out_pend_q && bk_valid);
    assign cmd_fire   = cmd_valid && cmd_ready;
    assign cmd_in_add = (cmd_msg.op == tf_types_pkg::CMD_ADD);

    assign is_add  = (cmd_q.op == tf_types_pkg::CMD_ADD);
    assign is_red  = (cmd_q.op == tf_types_pkg::CMD_EXEC) || (cmd_q.op == tf_types_pkg::CMD_CANCEL);
    assign is_rep  = (cmd_q.op == tf_types_pkg::CMD_REPLACE);
    assign is_book = is_add || is_red || is_rep || (cmd_q.op == tf_types_pkg::CMD_DELETE);

    // -------------------------------------------------------------------------
    // Init sweep
    // -------------------------------------------------------------------------
    logic [INIT_W-1:0] init_cnt_q;
    logic              in_init;

    assign in_init = (state_q == S_INIT);

    always_ff @(posedge clk) begin
        if (rst) begin
            init_cnt_q <= '0;
            init_done  <= 1'b0;
        end else if (in_init) begin
            init_cnt_q <= init_cnt_q + INIT_W'(1);
            init_done  <= (init_cnt_q == INIT_W'(INIT_LEN - 1));
        end
    end

    // -------------------------------------------------------------------------
    // Order table: ORDER_WAYS banks, one set read or written per cycle
    // -------------------------------------------------------------------------
    logic [63:0]                         hash_in, hash_new;
    logic [SET_AW-1:0]                   idx_q, idx_new_q;    // sets of order_ref, new_order_ref
    logic                                ord_rd_en;
    logic [SET_AW-1:0]                   ord_rd_addr, ord_wr_addr;
    logic [ORDER_WAYS-1:0]               ord_wr_en;
    tf_types_pkg::tf_ord_entry_t         ord_wr_ent;
    logic [ORDER_WAYS-1:0][ORD_W-1:0]    ord_rd_data;
    logic [ORDER_WAYS-1:0][ORD_W-1:0]    set_q;               // registered EBR output

    assign hash_in  = tf_types_pkg::tf_hash_order_ref(cmd_msg.order_ref);
    assign hash_new = tf_types_pkg::tf_hash_order_ref(cmd_q.new_order_ref);

    assign ord_rd_en   = cmd_fire || (state_q == S_RD);
    assign ord_rd_addr = (state_q == S_RD) ? hash_new[SET_AW-1:0] : hash_in[SET_AW-1:0];

    // Tag compare. ref_q is order_ref in S_CHK and, for 'U', new_order_ref in S_DEC.
    logic [63:0]                 ref_q;
    logic                        excl_q;       // 'U' in S_DEC with both refs in one set
    logic [ORDER_WAYS-1:0]       old_way_q;    // slot of the order being reduced/freed
    logic [ORDER_WAYS-1:0]       way_occ, way_hit, way_free;
    logic [ORD_W-1:0]            hit_bits;
    tf_types_pkg::tf_ord_entry_t hit_ent;

    genvar w;
    generate
        for (w = 0; w < ORDER_WAYS; w = w + 1) begin : gen_way
            tf_types_pkg::tf_ord_entry_t ent;

            tf_ram_sdp #(
                .WIDTH     (ORD_W),
                .DEPTH     (ORDER_SETS),
                .INIT_ZERO (1'b0)
            ) u_ram (
                .clk     (clk),
                .wr_en   (ord_wr_en[w]),
                .wr_addr (ord_wr_addr),
                .wr_data (ord_wr_ent),
                .rd_en   (ord_rd_en),
                .rd_addr (ord_rd_addr),
                .rd_data (ord_rd_data[w])
            );

            assign ent        = set_q[w];
            assign way_occ[w] = ent.valid && !(excl_q && old_way_q[w]);
            assign way_hit[w] = way_occ[w] && (ent.order_ref == ref_q);

            if (w == 0) begin : gen_first
                assign way_free[w] = !way_occ[w];
            end else begin : gen_rest
                assign way_free[w] = !way_occ[w] && (&way_occ[w-1:0]);
            end

            wire _unused_ok = &{1'b0, ent};  // only valid and order_ref are compared here
        end
    endgenerate

    always_comb begin
        hit_bits = '0;
        for (int i = 0; i < ORDER_WAYS; i = i + 1) begin
            hit_bits = hit_bits | (set_q[i] & {ORD_W{way_hit[i]}});
        end
    end
    assign hit_ent = hit_bits;

    // Old order as found in S_CHK, valid from S_DEC on (not Add).
    logic        old_hit_q, old_sym_ok_q, old_side_q, old_inlv_q;
    logic [31:0] old_px_q, old_sh_q;
    logic        old_ok;
    logic        red_all;    // the old order leaves the table
    logic        red_over;   // executed/cancelled more than was resting
    logic        red_none;   // zero-share execute/cancel
    logic [31:0] red_sh;     // shares taken off the old order

    assign old_ok   = old_hit_q && old_sym_ok_q;
    assign red_over = is_red && (cmd_q.shares > old_sh_q);
    assign red_none = is_red && (cmd_q.shares == '0);
    assign red_all  = !is_red || (cmd_q.shares >= old_sh_q);
    assign red_sh   = red_all ? old_sh_q : cmd_q.shares;

    // Admission of a new order: Add in S_CHK, 'U' in S_DEC.
    logic                  ins_try, ins_zero, ins_dup, ins_full, ins_ok;
    logic [ORDER_WAYS-1:0] ins_way_q;
    logic                  ins_coll_q;

    assign ins_try  = ((state_q == S_CHK) && is_add && (|sym_sel))
                   || ((state_q == S_DEC) && is_rep && old_ok);
    assign ins_zero = (cmd_q.shares == '0);
    assign ins_dup  = |way_hit;
    assign ins_full = &way_occ;
    assign ins_ok   = ins_try && !ins_zero && !ins_dup && !ins_full;

    // -------------------------------------------------------------------------
    // Level engine operands, stable from the compare stage of row 0 on
    // -------------------------------------------------------------------------
    logic        op_side_q;
    logic        op_add_q;     // insert op_new_*
    logic        op_sub_q;     // take op_old_sh_q off the level at op_old_px_q
    logic        op_del_q;     // ... and one order
    logic [31:0] op_new_px_q, op_new_sh_q, op_old_px_q, op_old_sh_q;
    logic [32:0] op_delta_q;   // added to a level at op_new_px_q; modulo 2^33
    logic        same_px;

    assign same_px = is_rep && old_inlv_q && (old_px_q == cmd_q.price);

    // -------------------------------------------------------------------------
    // Level table: LEVEL_BANKS banks, one row of consecutive ranks per cycle
    // -------------------------------------------------------------------------
    logic                      lvl_start;
    logic                      lvl_rd_en;
    logic [LVL_AW-1:0]         lvl_rd_addr, lvl_wr_addr;
    logic                      lvl_wr_en;
    logic [NB-1:0][LVL_W-1:0]  lvl_rd_data;
    logic                      rd_act_q;     // reading rows 1.. of the current pass
    logic [ROW_W-1:0]          rd_row_q;
    logic [ROW_W-1:0]          d_row_q;      // row in the merge stage
    logic                      d_last;
    logic                      lvl_act;      // merge stage writes row d_row_q

    assign lvl_start = (cmd_fire && cmd_in_add) || ((state_q == S_CHK) && !is_add);
    assign lvl_rd_en = lvl_start || rd_act_q;

    always_comb begin
        if (state_q == S_IDLE) begin
            lvl_rd_addr = lvl_addr(cmd_msg.sym_idx, cmd_msg.side, '0);
        end else if ((state_q == S_CHK) && !is_add) begin
            lvl_rd_addr = lvl_addr(cmd_q.sym_idx, hit_ent.side, '0);
        end else begin
            lvl_rd_addr = lvl_addr(cmd_q.sym_idx, op_side_q, rd_row_q);
        end
    end

    always_ff @(posedge clk) begin
        if (rst) begin
            rd_act_q <= 1'b0;
            rd_row_q <= '0;
        end else if (lvl_start) begin
            rd_act_q <= (LEVEL_ROWS > 1);
            rd_row_q <= ROW_W'(1);
        end else if (fin || (rd_row_q == LAST_ROW)) begin
            rd_act_q <= 1'b0;
        end else begin
            rd_row_q <= rd_row_q + ROW_W'(1);
        end
    end

    // Compare stage: classify each level of the row and apply in-place quantity changes.
    logic [NB-1:0][LVL_W-1:0] c_row_q;    // registered EBR output
    logic [NB-1:0][LVL_W-1:0] c_ent;      // level after the in-place change
    logic [NB-1:0]            c_val;      // level exists
    logic [NB-1:0]            c_better;   // strictly better than the new price
    logic [NB-1:0]            c_new;      // new order joins this level
    logic [NB-1:0]            c_old;      // old order leaves/reduces this level
    logic [NB-1:0]            c_kill;     // level loses its last order
    logic [NB-1:0]            c_ovf;      // quantity saturated

    // Merge stage: the same row one cycle later, while row + 1 is in the compare stage.
    logic [NB-1:0][LVL_W-1:0] d_ent_q;
    logic [NB-1:0]            d_val_q, d_better_q, d_new_q, d_old_q, d_kill_q, d_ovf_q;
    logic [NB-1:0][LVL_W-1:0] d_out;

    genvar b;
    generate
        for (b = 0; b < NB; b = b + 1) begin : gen_bank
            tf_types_pkg::tf_lvl_entry_t cur, upd;
            logic                        px_lt, px_eq, one_order;
            logic [32:0]                 sum, dif;

            tf_ram_sdp #(
                .WIDTH     (LVL_W),
                .DEPTH     (LVL_ADDRS),
                .INIT_ZERO (1'b0)
            ) u_ram (
                .clk     (clk),
                .wr_en   (lvl_wr_en),
                .wr_addr (lvl_wr_addr),
                .wr_data (d_out[b]),
                .rd_en   (lvl_rd_en),
                .rd_addr (lvl_rd_addr),
                .rd_data (lvl_rd_data[b])
            );

            assign cur         = c_row_q[b];
            assign px_lt       = (cur.price < op_new_px_q);
            assign px_eq       = (cur.price == op_new_px_q);
            assign one_order   = (cur.order_cnt == 16'd1);
            assign c_val[b]    = |cur.order_cnt;
            assign c_better[b] = c_val[b] && !px_eq
                              && ((op_side_q == tf_types_pkg::TF_SIDE_SELL) ? px_lt : !px_lt);
            assign c_new[b]    = c_val[b] && op_add_q && px_eq;
            assign c_old[b]    = c_val[b] && op_sub_q && (cur.price == op_old_px_q);
            assign c_kill[b]   = c_old[b] && op_del_q && one_order && !c_new[b];

            assign sum = {1'b0, cur.shares} + op_delta_q;
            assign dif = {1'b0, cur.shares} - {1'b0, op_old_sh_q};

            always_comb begin
                upd      = cur;
                c_ovf[b] = 1'b0;
                if (c_new[b] && c_old[b] && (one_order || dif[32])) begin
                    // 'U' at an unchanged price: nothing is left once the old order is gone.
                    upd.shares = op_new_sh_q;
                end else if (c_new[b]) begin
                    upd.shares = sum[32] ? 32'hFFFF_FFFF : sum[31:0];
                    c_ovf[b]   = sum[32];
                end else if (c_old[b]) begin
                    upd.shares = dif[32] ? 32'd0 : dif[31:0];
                end
                if (c_new[b] && !c_old[b]) begin
                    upd.order_cnt = cur.order_cnt + 16'd1;
                end else if (c_old[b] && !c_new[b] && op_del_q) begin
                    upd.order_cnt = cur.order_cnt - 16'd1;
                end
            end
            assign c_ent[b] = upd;
        end
    endgenerate

    always_ff @(posedge clk) begin
        if (rst) begin
            c_row_q    <= '0;
            d_ent_q    <= '0;
            d_val_q    <= '0;
            d_better_q <= '0;
            d_new_q    <= '0;
            d_old_q    <= '0;
            d_kill_q   <= '0;
            d_ovf_q    <= '0;
        end else begin
            c_row_q    <= lvl_rd_data;
            d_ent_q    <= c_ent;
            d_val_q    <= c_val;
            d_better_q <= c_better;
            d_new_q    <= c_new;
            d_old_q    <= c_old;
            d_kill_q   <= c_kill;
            d_ovf_q    <= c_ovf;
        end
    end

    // Row-to-row state of the merge stage.
    logic             rem_prev_q;     // a level was removed in an earlier row
    logic             ins_prev_q;     // the new level was placed at or before this row's rank 0
    logic             ins_last_q;     // ii of the previous row's last rank
    logic             join_prev_q;    // the new order joined a level in an earlier row
    logic             placed_prev_q;  // new order joined or placed in an earlier row
    logic             found_prev_q;   // old level found in an earlier row
    logic             down_prev_q;    // the previous row's last level moves into this row
    logic [LVL_W-1:0] ent_prev_q;

    // Index NB is rank 0 of the next row, seen through the compare stage.
    logic             nx_val, nx_better, nx_new;
    logic [LVL_W-1:0] nx_ent;
    logic [NB:0]      rr, ii;
    logic [NB-1:0]    sel_same, sel_up, sel_down, sel_new;
    logic             join_now, placed_now, found_now, down_now, more;
    logic             ins_open;
    tf_types_pkg::tf_lvl_entry_t new_ent;

    assign d_last    = (d_row_q == LAST_ROW);
    assign nx_val    = !d_last && c_val[0];
    assign nx_better = !d_last && c_better[0];
    assign nx_new    = !d_last && c_new[0];
    assign nx_ent    = c_ent[0] & {LVL_W{!d_last}};

    assign new_ent.order_cnt = 16'd1;
    assign new_ent.price     = op_new_px_q;
    assign new_ent.shares    = op_new_sh_q;

    assign lvl_act  = (state_q == S_LVL) && (op_add_q || op_sub_q);
    assign join_now = |d_new_q;
    assign ins_open = op_add_q && !join_prev_q && !join_now;

    assign rr[0]  = rem_prev_q;
    assign ii[NB] = ins_prev_q || (ins_open && !nx_better && !nx_new);

    generate
        for (b = 0; b < NB; b = b + 1) begin : gen_merge
            logic             ii_above;    // ii of the rank above
            logic             down_in;     // the level above moves down into this rank
            logic [LVL_W-1:0] ent_above, ent_below;

            assign rr[b+1] = rem_prev_q || (|d_kill_q[b:0]);
            assign ii[b]   = ins_prev_q || (ins_open && !d_better_q[b]);

            if (b == 0) begin : gen_above_prev_row
                assign ii_above  = ins_last_q;
                assign down_in   = down_prev_q;
                assign ent_above = ent_prev_q;
            end else begin : gen_above_same_row
                assign ii_above  = ii[b-1];
                assign down_in   = ii[b-1] && !rr[b-1] && !d_kill_q[b-1];
                assign ent_above = d_ent_q[b-1];
            end
            if (b == NB - 1) begin : gen_below_next_row
                assign ent_below = nx_ent;
            end else begin : gen_below_same_row
                assign ent_below = d_ent_q[b+1];
            end

            // At most one select is active. All are 0 outside a pass, so d_out is 0 during init.
            assign sel_same[b] = lvl_act && !d_kill_q[b] && (rr[b] == ii[b]);
            assign sel_up[b]   = lvl_act && rr[b+1] && !ii[b+1];
            assign sel_down[b] = lvl_act && down_in;
            assign sel_new[b]  = lvl_act && ((ii[b] && !ii_above && !rr[b])
                                          || (ii[b+1] && !ii[b] && rr[b+1]));

            assign d_out[b] = ({LVL_W{sel_same[b]}} & d_ent_q[b])
                            | ({LVL_W{sel_up[b]}}   & ent_below)
                            | ({LVL_W{sel_down[b]}} & ent_above)
                            | ({LVL_W{sel_new[b]}}  & new_ent);
        end
    endgenerate

    assign placed_now = placed_prev_q || join_now || (|sel_new);
    assign found_now  = found_prev_q || (|d_old_q);
    assign down_now   = ii[NB-1] && !rr[NB-1] && !d_kill_q[NB-1];

    // Does any row below still have to change (or be searched)?
    assign more = !d_last && ((op_add_q && !placed_now)
                           || (op_sub_q && !found_now && nx_val)
                           || (down_now && d_val_q[NB-1])
                           || (rr[NB] && !ii[NB] && nx_val));

    always_ff @(posedge clk) begin
        if (rst || (state_q != S_LVL)) begin
            d_row_q       <= '0;
            rem_prev_q    <= 1'b0;
            ins_prev_q    <= 1'b0;
            ins_last_q    <= 1'b0;
            join_prev_q   <= 1'b0;
            placed_prev_q <= 1'b0;
            found_prev_q  <= 1'b0;
            down_prev_q   <= 1'b0;
            ent_prev_q    <= '0;
        end else begin
            d_row_q       <= d_row_q + ROW_W'(1);
            rem_prev_q    <= rr[NB];
            ins_prev_q    <= ii[NB];
            ins_last_q    <= ii[NB-1];
            join_prev_q   <= join_prev_q || join_now;
            placed_prev_q <= placed_now;
            found_prev_q  <= found_now;
            down_prev_q   <= down_now;
            ent_prev_q    <= d_ent_q[NB-1];
        end
    end

    assign lvl_wr_en   = lvl_act || (in_init && (int'(init_cnt_q) < LVL_ADDRS));
    assign lvl_wr_addr = in_init ? LVL_AW'(init_cnt_q)
                                 : lvl_addr(cmd_q.sym_idx, op_side_q, d_row_q);

    // -------------------------------------------------------------------------
    // Sequencer
    // -------------------------------------------------------------------------
    logic fin_lvl;

    assign fin_lvl = (state_q == S_LVL) && !(lvl_act && more);
    assign fin     = fin_lvl
                  || ((state_q == S_RD) && !is_book)
                  || ((state_q == S_DEC) && !old_ok);

    always_ff @(posedge clk) begin
        if (rst) begin
            state_q <= S_INIT;
        end else begin
            case (state_q)
                S_INIT:  if (init_cnt_q == INIT_W'(INIT_LEN - 1)) state_q <= S_IDLE;
                S_IDLE:  if (cmd_fire) state_q <= S_RD;
                S_RD:    state_q <= fin ? S_IDLE : S_CHK;
                S_CHK:   state_q <= is_add ? S_LVL : S_DEC;
                S_DEC:   state_q <= fin ? S_IDLE : S_CMP;
                S_CMP:   state_q <= S_LVL;
                S_LVL:   if (fin) state_q <= S_IDLE;
                default: state_q <= S_INIT;
            endcase
        end
    end

    always_ff @(posedge clk) begin
        if (rst) begin
            cmd_q        <= '0;
            idx_q        <= '0;
            idx_new_q    <= '0;
            set_q        <= '0;
            ref_q        <= '0;
            excl_q       <= 1'b0;
            old_way_q    <= '0;
            old_hit_q    <= 1'b0;
            old_sym_ok_q <= 1'b0;
            old_side_q   <= 1'b0;
            old_inlv_q   <= 1'b0;
            old_px_q     <= '0;
            old_sh_q     <= '0;
            ins_way_q    <= '0;
            ins_coll_q   <= 1'b0;
            op_side_q    <= 1'b0;
            op_add_q     <= 1'b0;
            op_sub_q     <= 1'b0;
            op_del_q     <= 1'b0;
            op_new_px_q  <= '0;
            op_new_sh_q  <= '0;
            op_old_px_q  <= '0;
            op_old_sh_q  <= '0;
            op_delta_q   <= '0;
        end else begin
            set_q     <= ord_rd_data;
            idx_new_q <= hash_new[SET_AW-1:0];

            if (cmd_fire) begin
                cmd_q       <= cmd_msg;
                idx_q       <= hash_in[SET_AW-1:0];
                ref_q       <= cmd_msg.order_ref;
                excl_q      <= 1'b0;
                op_side_q   <= cmd_msg.side;
                op_add_q    <= cmd_in_add;
                op_sub_q    <= 1'b0;
                op_del_q    <= 1'b0;
                op_new_px_q <= cmd_msg.price;
                op_new_sh_q <= cmd_msg.shares;
                op_delta_q  <= {1'b0, cmd_msg.shares};
            end

            if (state_q == S_CHK) begin
                if (is_rep) begin
                    ref_q  <= cmd_q.new_order_ref;
                    excl_q <= (idx_new_q == idx_q);
                end
                if (!is_add) begin
                    op_side_q <= hit_ent.side;
                end
                old_way_q    <= way_hit;
                old_hit_q    <= |way_hit;
                old_sym_ok_q <= (hit_ent.sym_idx == cmd_q.sym_idx);
                old_side_q   <= hit_ent.side;
                old_inlv_q   <= hit_ent.in_levels;
                old_px_q     <= hit_ent.price;
                old_sh_q     <= hit_ent.shares;
            end

            if (state_q == S_DEC) begin
                op_sub_q    <= old_ok && old_inlv_q && !red_none;
                op_del_q    <= red_all;
                op_old_px_q <= old_px_q;
                op_old_sh_q <= red_sh;
                if (same_px) begin
                    op_delta_q <= {1'b0, cmd_q.shares} - {1'b0, old_sh_q};
                end
            end

            if (((state_q == S_CHK) && is_add) || (state_q == S_DEC)) begin
                op_add_q   <= ins_ok;
                ins_way_q  <= way_free;
                ins_coll_q <= |way_occ;
            end
        end
    end

    // Order table writes: init sweep, old order in S_DEC, new order in the last S_LVL cycle.
    logic ord_wr_old, ord_wr_new;

    assign ord_wr_old = (state_q == S_DEC) && old_ok && !red_none;
    assign ord_wr_new = fin_lvl && op_add_q;

    always_comb begin
        ord_wr_en   = '0;
        ord_wr_addr = is_rep ? idx_new_q : idx_q;
        ord_wr_ent  = '0;
        if (in_init) begin
            ord_wr_en   = {ORDER_WAYS{int'(init_cnt_q) < ORDER_SETS}};
            ord_wr_addr = SET_AW'(init_cnt_q);
        end else if (state_q == S_DEC) begin
            ord_wr_en            = old_way_q & {ORDER_WAYS{ord_wr_old}};
            ord_wr_addr          = idx_q;
            ord_wr_ent.valid     = !red_all;
            ord_wr_ent.sym_idx   = cmd_q.sym_idx;
            ord_wr_ent.side      = old_side_q;
            ord_wr_ent.in_levels = old_inlv_q;
            ord_wr_ent.order_ref = cmd_q.order_ref;
            ord_wr_ent.price     = old_px_q;
            ord_wr_ent.shares    = old_sh_q - cmd_q.shares;
        end else begin
            ord_wr_en            = ins_way_q & {ORDER_WAYS{ord_wr_new}};
            ord_wr_ent.valid     = 1'b1;
            ord_wr_ent.sym_idx   = cmd_q.sym_idx;
            ord_wr_ent.side      = op_side_q;
            ord_wr_ent.in_levels = placed_now;
            ord_wr_ent.order_ref = ref_q;
            ord_wr_ent.price     = op_new_px_q;
            ord_wr_ent.shares    = op_new_sh_q;
        end
    end

    // -------------------------------------------------------------------------
    // Top-K mirror and update output
    // -------------------------------------------------------------------------
    logic [NUM_SYMBOLS-1:0][1:0][TOP_K-1:0][LVL_W-1:0] mir_q;
    logic [1:0][TOP_K-1:0][LVL_W-1:0]                  snap_d, snap_q;  // before the command
    logic [TOP_K-1:0][LVL_W-1:0]                       top_q;           // rewritten ranks
    logic [TOP_K-1:0]                                  top_we, top_we_q, top_chg;
    logic [TOP_K-1:0][LVL_W-1:0]                       top_d;
    logic                                              out_load;

    genvar s, k;
    generate
        for (s = 0; s < NUM_SYMBOLS; s = s + 1) begin : gen_sym
            assign sym_sel[s] = (cmd_q.sym_idx == SYM_W'(s));
        end
        for (k = 0; k < TOP_K; k = k + 1) begin : gen_top
            if (k < LEVEL_BANKS * LEVEL_ROWS) begin : gen_tracked
                assign top_we[k] = lvl_act && (d_row_q == ROW_W'(k / NB));
                assign top_d[k]  = d_out[k % NB];
            end else begin : gen_absent
                assign top_we[k] = 1'b0;
                assign top_d[k]  = '0;
            end
            assign top_chg[k] = top_we_q[k] && (top_q[k] != snap_q[op_side_q][k]);
        end
    endgenerate

    always_comb begin
        snap_d = '0;
        for (int i = 0; i < NUM_SYMBOLS; i = i + 1) begin
            snap_d = snap_d | (mir_q[i] & {(2 * TOP_K * LVL_W){sym_sel[i]}});
        end
    end

    always_ff @(posedge clk) begin
        if (rst) begin
            mir_q    <= '0;
            snap_q   <= '0;
            top_q    <= '0;
            top_we_q <= '0;
        end else begin
            if (state_q == S_RD) begin
                snap_q <= snap_d;
            end
            if (cmd_fire) begin
                top_we_q <= '0;
            end
            for (int j = 0; j < TOP_K; j = j + 1) begin
                if (top_we[j]) begin
                    top_q[j]    <= top_d[j];
                    top_we_q[j] <= 1'b1;
                    for (int i = 0; i < NUM_SYMBOLS; i = i + 1) begin
                        if (sym_sel[i] && !op_side_q) mir_q[i][0][j] <= top_d[j];
                        if (sym_sel[i] &&  op_side_q) mir_q[i][1][j] <= top_d[j];
                    end
                end
            end
        end
    end

    // The update is assembled one cycle after the command finished, from registers that the
    // next command cannot touch before that cycle ends.
    tf_types_pkg::tf_book_update_t upd_d;
    tf_types_pkg::tf_lvl_entry_t   bid_ent, ask_ent;

    assign out_load = out_pend_q && (!bk_valid || bk_ready);

    always_comb begin
        upd_d               = '0;
        bid_ent             = '0;
        ask_ent             = '0;
        upd_d.sym_idx       = cmd_q.sym_idx;
        upd_d.stock_symbol  = cmd_q.stock_symbol;
        upd_d.sym_halted    = cmd_q.sym_halted;
        upd_d.seq           = cmd_q.seq;
        upd_d.rx_ts         = cmd_q.rx_ts;
        upd_d.msg_type      = cmd_q.msg_type;
        upd_d.bbo_changed   = top_chg[0];
        upd_d.top5_changed  = |top_chg;
        upd_d.book_degraded = book_degraded;
        for (int i = 0; i < TOP_K; i = i + 1) begin
            bid_ent = (top_we_q[i] && !op_side_q) ? top_q[i] : snap_q[0][i];
            ask_ent = (top_we_q[i] &&  op_side_q) ? top_q[i] : snap_q[1][i];
            upd_d.bid_valid[i] = |bid_ent.order_cnt;
            upd_d.bid_price[i] = bid_ent.price;
            upd_d.bid_qty[i]   = bid_ent.shares;
            upd_d.bid_cnt[i]   = bid_ent.order_cnt;
            upd_d.ask_valid[i] = |ask_ent.order_cnt;
            upd_d.ask_price[i] = ask_ent.price;
            upd_d.ask_qty[i]   = ask_ent.shares;
            upd_d.ask_cnt[i]   = ask_ent.order_cnt;
        end
    end

    always_ff @(posedge clk) begin
        if (rst) begin
            out_pend_q <= 1'b0;
            bk_valid   <= 1'b0;
            bk_upd     <= '0;
        end else begin
            if (fin) begin
                out_pend_q <= 1'b1;
            end else if (out_load) begin
                out_pend_q <= 1'b0;
            end
            if (out_load) begin
                bk_valid <= 1'b1;
                bk_upd   <= upd_d;
            end else if (bk_ready) begin
                bk_valid <= 1'b0;
            end
        end
    end

    // -------------------------------------------------------------------------
    // Flags and counters
    // -------------------------------------------------------------------------
    localparam int EV_CMD   = 0;
    localparam int EV_COLL  = 1;
    localparam int EV_FULL  = 2;
    localparam int EV_DUP   = 3;
    localparam int EV_MISS  = 4;
    localparam int EV_OVER  = 5;
    localparam int EV_ZERO  = 6;
    localparam int EV_SYM   = 7;
    localparam int EV_LOVF  = 8;
    localparam int EV_EVICT = 9;
    localparam int EV_LMISS = 10;
    localparam int EV_QOVF  = 11;
    localparam int NUM_EV   = 12;

    logic [NUM_EV-1:0]       ev, ev_q;
    logic [NUM_EV-1:0][31:0] cnt_q;

    assign ev[EV_CMD]   = fin;
    assign ev[EV_COLL]  = ord_wr_new && ins_coll_q;
    assign ev[EV_FULL]  = ins_try && !ins_zero && !ins_dup && ins_full;
    assign ev[EV_DUP]   = ins_try && !ins_zero && ins_dup;
    assign ev[EV_MISS]  = (state_q == S_DEC) && !old_hit_q;
    assign ev[EV_OVER]  = (state_q == S_DEC) && old_ok && red_over;
    assign ev[EV_ZERO]  = ins_try && ins_zero && is_add;
    assign ev[EV_SYM]   = ((state_q == S_DEC) && old_hit_q && !old_sym_ok_q)
                       || ((state_q == S_CHK) && is_add && !(|sym_sel));
    assign ev[EV_LOVF]  = lvl_act && d_last && op_add_q && !placed_now;
    assign ev[EV_EVICT] = lvl_act && d_last && down_now && d_val_q[NB-1];
    assign ev[EV_LMISS] = lvl_act && fin_lvl && op_sub_q && !found_now;
    assign ev[EV_QOVF]  = lvl_act && (|d_ovf_q);

    always_ff @(posedge clk) begin
        if (rst) begin
            ev_q  <= '0;
            cnt_q <= '0;
        end else begin
            ev_q <= ev;
            for (int i = 0; i < NUM_EV; i = i + 1) begin
                if (ev_q[i] && (cnt_q[i] != 32'hFFFF_FFFF)) begin
                    cnt_q[i] <= cnt_q[i] + 32'd1;
                end
            end
        end
    end

    assign stat_cmd_cnt            = cnt_q[EV_CMD];
    assign stat_collision_cnt      = cnt_q[EV_COLL];
    assign stat_table_full_cnt     = cnt_q[EV_FULL];
    assign stat_dup_ref_cnt        = cnt_q[EV_DUP];
    assign stat_order_miss_cnt     = cnt_q[EV_MISS];
    assign stat_over_exec_cnt      = cnt_q[EV_OVER];
    assign stat_zero_qty_cnt       = cnt_q[EV_ZERO];
    assign stat_sym_mismatch_cnt   = cnt_q[EV_SYM];
    assign stat_level_overflow_cnt = cnt_q[EV_LOVF];
    assign stat_level_evict_cnt    = cnt_q[EV_EVICT];
    assign stat_level_miss_cnt     = cnt_q[EV_LMISS];
    assign stat_qty_overflow_cnt   = cnt_q[EV_QOVF];

    always_ff @(posedge clk) begin
        if (rst) begin
            book_degraded       <= 1'b0;
            flag_table_full     <= 1'b0;
            flag_dup_ref        <= 1'b0;
            flag_order_miss     <= 1'b0;
            flag_over_exec      <= 1'b0;
            flag_sym_mismatch   <= 1'b0;
            flag_level_overflow <= 1'b0;
            last_full_ref       <= '0;
            stat_live_orders    <= '0;
            stat_peak_orders    <= '0;
        end else begin
            book_degraded       <= book_degraded       || ev[EV_FULL] || ev[EV_EVICT];
            flag_table_full     <= flag_table_full     || ev[EV_FULL];
            flag_dup_ref        <= flag_dup_ref        || ev[EV_DUP];
            flag_order_miss     <= flag_order_miss     || ev[EV_MISS];
            flag_over_exec      <= flag_over_exec      || ev[EV_OVER];
            flag_sym_mismatch   <= flag_sym_mismatch   || ev[EV_SYM];
            flag_level_overflow <= flag_level_overflow || ev[EV_LOVF] || ev[EV_EVICT];
            if (ev[EV_FULL]) begin
                last_full_ref <= ref_q;
            end
            if (ord_wr_new) begin
                stat_live_orders <= stat_live_orders + 16'd1;
            end else if (ord_wr_old && red_all) begin
                stat_live_orders <= stat_live_orders - 16'd1;
            end
            if (stat_live_orders > stat_peak_orders) begin
                stat_peak_orders <= stat_live_orders;
            end
        end
    end

    // Bits that exist in the frozen structs or the 64-bit hash but are not needed here.
    wire _unused_ok = &{1'b0, cmd_q.event_code, cmd_q.side, hash_in, hash_new, hit_ent};

endmodule
