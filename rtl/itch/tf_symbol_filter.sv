// Symbol filter (docs/architecture.md 4.6): 8-entry stock_locate CAM in registers, one-cycle lookup.
//
// Slot i matches when cfg_sym_en[i] is set and the message locate equals the slot's locate, which is
// cfg_static_locate[i] when cfg_static_locate_en[i] is set, else the one learned from 'R'. If several
// slots share a locate the lowest index wins.
//
// Every message takes one cycle; the input stalls only while a command waits for cmd_ready.
//
// Each message is accounted as follows: 'S' and matching A/F/E/C/X/D/U in stat_pass_cnt (when
// loaded into the command register), 'R' for a configured symbol in stat_dir_bind_cnt, 'H' for a
// matching slot in sym_halted only, and everything else in stat_filtered_cnt.
module tf_symbol_filter (
    input  logic                                            clk,
    input  logic                                            rst,

    input  logic [tf_types_pkg::TF_NUM_SYMBOLS-1:0]         cfg_sym_en,
    input  logic [tf_types_pkg::TF_NUM_SYMBOLS-1:0][63:0]   cfg_sym_name,
    input  logic [tf_types_pkg::TF_NUM_SYMBOLS-1:0]         cfg_static_locate_en,
    input  logic [tf_types_pkg::TF_NUM_SYMBOLS-1:0][15:0]   cfg_static_locate,
    input  logic                                            cfg_assume_trading_default,

    input  logic                                            dec_valid,
    output logic                                            dec_ready,
    input  tf_types_pkg::tf_itch_msg_t                      dec_msg,

    output logic                                            cmd_valid,
    input  logic                                            cmd_ready,
    output tf_types_pkg::tf_book_cmd_t                      cmd_msg,

    output logic [31:0]                                     stat_pass_cnt,
    output logic [31:0]                                     stat_filtered_cnt,
    output logic [31:0]                                     stat_dir_bind_cnt,
    output logic [tf_types_pkg::TF_NUM_SYMBOLS-1:0]         sym_locate_valid,   // slot can match
    output logic [tf_types_pkg::TF_NUM_SYMBOLS-1:0]         sym_halted,
    output logic [7:0]                                      last_sys_event
);
    localparam int N = tf_types_pkg::TF_NUM_SYMBOLS;
    localparam logic [7:0] STATE_TRADING = 8'h54;               // 'T'

    function automatic logic [31:0] sat_inc(input logic [31:0] cnt, input logic en);
        sat_inc = (en && (cnt != 32'hFFFF_FFFF)) ? cnt + 32'd1 : cnt;
    endfunction

    logic [N-1:0][15:0] locate_q;       // learned from 'R'
    logic [N-1:0]       locate_valid_q;
    logic [N-1:0]       bind_slot;      // 'R' accepted for this slot
    logic [N-1:0][15:0] cam_loc_q;      // locate each slot compares against, static or learned
    logic [N-1:0]       cam_valid_q;
    logic [N-1:0]       halt_known_q;   // an 'H' has been seen for the slot
    logic [N-1:0]       halted_q;

    assign sym_locate_valid = cam_valid_q;
    // Until the first 'H', a slot follows the configured default.
    assign sym_halted = (halt_known_q & halted_q)
                      | (~halt_known_q & {N{!cfg_assume_trading_default}});

    // -------------------------------------------------------------------------
    // Lookup
    // -------------------------------------------------------------------------
    logic [N-1:0] loc_hit, name_hit;
    always_comb begin
        for (int i = 0; i < N; i++) begin
            loc_hit[i]  = cam_valid_q[i] && (dec_msg.stock_locate == cam_loc_q[i]);
            name_hit[i] = cfg_sym_en[i] && (dec_msg.stock_symbol == cfg_sym_name[i]);
        end
    end

    logic [tf_types_pkg::TF_SYM_W-1:0] sel_idx;     // lowest matching slot
    always_comb begin
        sel_idx = '0;
        for (int i = N - 1; i >= 0; i--) begin
            if (loc_hit[i]) sel_idx = tf_types_pkg::TF_SYM_W'(i);
        end
    end

    // -------------------------------------------------------------------------
    // Classification
    // -------------------------------------------------------------------------
    tf_types_pkg::tf_book_op_e op;
    logic is_sys, is_dir, is_act, is_book, emit;

    always_comb begin
        op      = tf_types_pkg::CMD_SYS;
        is_sys  = 1'b0;
        is_dir  = 1'b0;
        is_act  = 1'b0;
        is_book = 1'b0;
        case (dec_msg.kind)
            tf_types_pkg::ITCH_KIND_SYS:     is_sys = 1'b1;
            tf_types_pkg::ITCH_KIND_DIR:     is_dir = 1'b1;
            tf_types_pkg::ITCH_KIND_TRD_ACT: is_act = 1'b1;
            tf_types_pkg::ITCH_KIND_ADD: begin
                op      = tf_types_pkg::CMD_ADD;
                is_book = 1'b1;
            end
            tf_types_pkg::ITCH_KIND_EXEC, tf_types_pkg::ITCH_KIND_EXEC_PX: begin
                op      = tf_types_pkg::CMD_EXEC;
                is_book = 1'b1;
            end
            tf_types_pkg::ITCH_KIND_CANCEL: begin
                op      = tf_types_pkg::CMD_CANCEL;
                is_book = 1'b1;
            end
            tf_types_pkg::ITCH_KIND_DELETE: begin
                op      = tf_types_pkg::CMD_DELETE;
                is_book = 1'b1;
            end
            tf_types_pkg::ITCH_KIND_REPLACE: begin
                op      = tf_types_pkg::CMD_REPLACE;
                is_book = 1'b1;
            end
            default: ;                          // ITCH_KIND_NONBOOK
        endcase
    end

    logic hit, take, bind_en, handled;
    logic ev_pass_q, ev_filtered_q, ev_bind_q;
    assign hit       = |loc_hit;
    assign emit      = is_sys || (is_book && hit);
    assign dec_ready = !cmd_valid || cmd_ready;
    assign take      = dec_valid && dec_ready;
    assign bind_en   = is_dir && (|name_hit);
    assign bind_slot = name_hit & {N{take && is_dir}};
    assign handled   = emit || bind_en || (is_act && hit);

    tf_types_pkg::tf_book_cmd_t cmd_d;
    always_comb begin
        cmd_d               = '0;
        cmd_d.op            = op;
        cmd_d.msg_type      = dec_msg.msg_type;
        cmd_d.side          = dec_msg.side;
        cmd_d.order_ref     = dec_msg.order_ref;
        cmd_d.new_order_ref = dec_msg.new_order_ref;
        cmd_d.price         = dec_msg.price;
        cmd_d.shares        = dec_msg.shares;
        cmd_d.seq           = dec_msg.seq;
        cmd_d.rx_ts         = dec_msg.rx_ts;
        cmd_d.event_code    = dec_msg.event_code;
        if (!is_sys) begin                      // system events carry no symbol
            cmd_d.sym_idx      = sel_idx;
            cmd_d.sym_halted   = sym_halted[sel_idx];
            cmd_d.stock_symbol = cfg_sym_name[sel_idx];
        end
    end

    always_ff @(posedge clk) begin
        if (rst) begin
            cmd_valid         <= 1'b0;
            cmd_msg           <= '0;
            locate_q          <= '0;
            locate_valid_q    <= '0;
            cam_loc_q         <= cfg_static_locate;
            cam_valid_q       <= cfg_sym_en & cfg_static_locate_en;
            halt_known_q      <= '0;
            halted_q          <= '0;
            last_sys_event    <= 8'd0;
            stat_pass_cnt     <= 32'd0;
            stat_filtered_cnt <= 32'd0;
            stat_dir_bind_cnt <= 32'd0;
            ev_pass_q         <= 1'b0;
            ev_filtered_q     <= 1'b0;
            ev_bind_q         <= 1'b0;
        end else begin
            if (dec_ready) begin
                cmd_valid <= dec_valid && emit;
                cmd_msg   <= cmd_d;             // don't care while cmd_valid is low
            end

            // The CAM entry sees an 'R' binding on the same edge as locate_q, so the next message
            // already matches. Static configuration takes effect one cycle after it changes.
            for (int i = 0; i < N; i++) begin
                cam_loc_q[i]   <= cfg_static_locate_en[i] ? cfg_static_locate[i]
                                : (bind_slot[i] ? dec_msg.stock_locate : locate_q[i]);
                cam_valid_q[i] <= cfg_sym_en[i]
                               && (cfg_static_locate_en[i] || bind_slot[i] || locate_valid_q[i]);
            end

            for (int i = 0; i < N; i++) begin
                if (bind_slot[i]) begin
                    locate_q[i]       <= dec_msg.stock_locate;
                    locate_valid_q[i] <= 1'b1;
                end
                if (take && is_act && loc_hit[i]) begin
                    halt_known_q[i] <= 1'b1;
                    halted_q[i]     <= (dec_msg.event_code != STATE_TRADING);
                end
            end

            if (take && is_sys) last_sys_event <= dec_msg.event_code;

            // Counters run one cycle behind the event.
            ev_pass_q         <= take && emit;
            ev_filtered_q     <= take && !handled;
            ev_bind_q         <= take && bind_en;
            stat_pass_cnt     <= sat_inc(stat_pass_cnt,     ev_pass_q);
            stat_filtered_cnt <= sat_inc(stat_filtered_cnt, ev_filtered_q);
            stat_dir_bind_cnt <= sat_inc(stat_dir_bind_cnt, ev_bind_q);
        end
    end

    // Not needed downstream (the command carries no tracking number, timestamp or MPID flags).
    wire _unused_ok = &{1'b0, dec_msg.tracking_num, dec_msg.timestamp_ns, dec_msg.has_mpid,
                        dec_msg.printable};

endmodule
