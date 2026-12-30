// ITCH 5.0 decoder (docs/architecture.md 4.5; byte offsets from docs/specs.md).
//
// Collects one tlast-delimited message (1..7 beats), then validates and decodes it into a registered
// tf_itch_msg_t: dec_valid rises two cycles after raw_tlast is accepted. The next message can be
// collected meanwhile, and raw_ready depends only on registered state.
//
// Each message is counted once: unknown type, else length mismatch (raw_msg_len or the bytes
// actually received), else bad field, else decoded. stat_decoded_cnt covers every emitted message;
// stat_book_msg_cnt is its A/F/E/C/X/D/U subset and stat_nonbook_cnt its ITCH_KIND_NONBOOK subset
// (S/R/H are in neither). Fields a message type does not carry are zero.
module tf_itch_decoder (
    input  logic                       clk,
    input  logic                       rst,

    input  logic                       raw_valid,
    output logic                       raw_ready,
    input  logic [63:0]                raw_tdata,
    input  logic [7:0]                 raw_tkeep,
    input  logic                       raw_tlast,
    input  logic [63:0]                raw_seq,
    input  logic [15:0]                raw_msg_len,
    input  logic [31:0]                raw_ts,

    output logic                       dec_valid,
    input  logic                       dec_ready,
    output tf_types_pkg::tf_itch_msg_t dec_msg,

    output logic [31:0]                stat_decoded_cnt,
    output logic [31:0]                stat_book_msg_cnt,
    output logic [31:0]                stat_nonbook_cnt,
    output logic [31:0]                stat_unknown_type_cnt,
    output logic [31:0]                stat_bad_len_cnt,
    output logic [31:0]                stat_bad_field_cnt
);
    // No decoded field lies beyond byte 35, so later bytes (up to the 50 B maximum) are counted for
    // the length check but not stored.
    localparam int BUF_BYTES = 36;
    localparam int BUF_W     = BUF_BYTES * 8;

    function automatic logic [31:0] sat_inc(input logic [31:0] cnt, input logic en);
        sat_inc = (en && (cnt != 32'hFFFF_FFFF)) ? cnt + 32'd1 : cnt;
    endfunction

    // Valid bytes in a contiguous MSB-first keep mask; 0 marks an illegal mask.
    function automatic logic [3:0] keep_to_nb(input logic [7:0] keep);
        case (keep)
            8'hFF:   keep_to_nb = 4'd8;
            8'hFE:   keep_to_nb = 4'd7;
            8'hFC:   keep_to_nb = 4'd6;
            8'hF8:   keep_to_nb = 4'd5;
            8'hF0:   keep_to_nb = 4'd4;
            8'hE0:   keep_to_nb = 4'd3;
            8'hC0:   keep_to_nb = 4'd2;
            8'h80:   keep_to_nb = 4'd1;
            default: keep_to_nb = 4'd0;
        endcase
    endfunction

    // -------------------------------------------------------------------------
    // Collect
    // -------------------------------------------------------------------------
    logic [BUF_W-1:0] buf_q;            // byte 0 at the MSB end
    logic [2:0]       idx_q;            // beat index, saturates at 7 (> 50 B, always a mismatch)
    logic [7:0]       spec_len_q;       // tf_itch_msg_len(type), 0 = unknown type
    logic             gappy_q;          // a non-final beat was not full
    logic             full_q;           // buf_q holds a complete message
    logic [6:0]       rx_len_q;         // bytes received
    logic             keep_bad_q;
    logic [15:0]      msg_len_q;
    logic [63:0]      seq_q;
    logic [31:0]      ts_q;

    logic             take, fire;
    logic [3:0]       nb;
    assign raw_ready = !(full_q && dec_valid);
    assign take      = raw_valid && raw_ready;
    assign fire      = full_q && (!dec_valid || dec_ready);
    assign nb        = keep_to_nb(raw_tkeep);

    always_ff @(posedge clk) begin
        if (rst) begin
            buf_q      <= '0;
            idx_q      <= 3'd0;
            spec_len_q <= 8'd0;
            gappy_q    <= 1'b0;
            full_q     <= 1'b0;
            rx_len_q   <= 7'd0;
            keep_bad_q <= 1'b0;
            msg_len_q  <= 16'd0;
            seq_q      <= 64'd0;
            ts_q       <= 32'd0;
        end else begin
            if (fire) full_q <= 1'b0;
            if (take) begin
                case (idx_q)
                    3'd0:    buf_q[BUF_W-1   -: 64] <= raw_tdata;
                    3'd1:    buf_q[BUF_W-65  -: 64] <= raw_tdata;
                    3'd2:    buf_q[BUF_W-129 -: 64] <= raw_tdata;
                    3'd3:    buf_q[BUF_W-193 -: 64] <= raw_tdata;
                    3'd4:    buf_q[BUF_W-257 -: 32] <= raw_tdata[63:32];
                    default: ;
                endcase
                if (idx_q == 3'd0) spec_len_q <= tf_types_pkg::tf_itch_msg_len(raw_tdata[63:56]);

                if (raw_tlast) begin
                    idx_q   <= 3'd0;
                    gappy_q <= 1'b0;
                end else begin
                    idx_q   <= (idx_q == 3'd7) ? 3'd7 : idx_q + 3'd1;
                    gappy_q <= gappy_q || (nb != 4'd8);
                end

                if (raw_tlast) begin
                    full_q     <= 1'b1;
                    rx_len_q   <= {1'b0, idx_q, 3'b000} + {3'd0, nb};
                    keep_bad_q <= gappy_q || (nb == 4'd0);
                    msg_len_q  <= raw_msg_len;
                    seq_q      <= raw_seq;
                    ts_q       <= raw_ts;
                end
            end
        end
    end

    // -------------------------------------------------------------------------
    // Validate and decode
    // -------------------------------------------------------------------------
    // Fields by first byte offset in the message (docs/specs.md).
    logic [7:0]  b0_type, b11, b19, b31;
    logic [63:0] q11, q19, q24;
    logic [31:0] w19, w20, w27, w31, w32;

    assign b0_type = buf_q[BUF_W-1        -: 8];
    assign b11     = buf_q[BUF_W-1-8*11   -: 8];
    assign b19     = buf_q[BUF_W-1-8*19   -: 8];
    assign b31     = buf_q[BUF_W-1-8*31   -: 8];
    assign q11     = buf_q[BUF_W-1-8*11   -: 64];
    assign q19     = buf_q[BUF_W-1-8*19   -: 64];
    assign q24     = buf_q[BUF_W-1-8*24   -: 64];
    assign w19     = buf_q[BUF_W-1-8*19   -: 32];
    assign w20     = buf_q[BUF_W-1-8*20   -: 32];
    assign w27     = buf_q[BUF_W-1-8*27   -: 32];
    assign w31     = buf_q[BUF_W-1-8*31   -: 32];
    assign w32     = buf_q[BUF_W-1-8*32   -: 32];

    tf_types_pkg::tf_itch_msg_t msg;
    logic known, len_ok, field_ok, is_book, is_nonbook, msg_ok;

    assign known  = (spec_len_q != 8'd0);
    assign len_ok = !keep_bad_q && ({1'b0, rx_len_q} == spec_len_q)
                  && (msg_len_q == {8'd0, spec_len_q});
    assign msg_ok = known && len_ok && field_ok;

    always_comb begin
        msg              = '0;
        msg.kind         = tf_types_pkg::ITCH_KIND_NONBOOK;
        msg.msg_type     = b0_type;
        msg.stock_locate = buf_q[BUF_W-1-8*1 -: 16];
        msg.tracking_num = buf_q[BUF_W-1-8*3 -: 16];
        msg.timestamp_ns = buf_q[BUF_W-1-8*5 -: 48];
        msg.seq          = seq_q;
        msg.rx_ts        = ts_q;
        field_ok         = 1'b1;
        is_book          = 1'b1;
        is_nonbook       = 1'b0;

        case (b0_type)
            tf_types_pkg::ITCH_T_SYS: begin
                msg.kind       = tf_types_pkg::ITCH_KIND_SYS;
                msg.event_code = b11;
                is_book        = 1'b0;
            end
            tf_types_pkg::ITCH_T_DIR: begin
                msg.kind         = tf_types_pkg::ITCH_KIND_DIR;
                msg.stock_symbol = q11;
                is_book          = 1'b0;
            end
            tf_types_pkg::ITCH_T_TRD_ACT: begin
                msg.kind         = tf_types_pkg::ITCH_KIND_TRD_ACT;
                msg.stock_symbol = q11;
                msg.event_code   = b19;
                is_book          = 1'b0;
            end
            tf_types_pkg::ITCH_T_ADD, tf_types_pkg::ITCH_T_ADD_MPID: begin
                msg.kind         = tf_types_pkg::ITCH_KIND_ADD;
                msg.has_mpid     = (b0_type == tf_types_pkg::ITCH_T_ADD_MPID);
                msg.order_ref    = q11;
                msg.side         = (b19 == 8'h53) ? tf_types_pkg::TF_SIDE_SELL
                                                  : tf_types_pkg::TF_SIDE_BUY;
                msg.shares       = w20;
                msg.stock_symbol = q24;
                msg.price        = w32;
                field_ok         = (b19 == 8'h42) || (b19 == 8'h53);    // 'B' / 'S'
            end
            tf_types_pkg::ITCH_T_EXEC: begin
                msg.kind      = tf_types_pkg::ITCH_KIND_EXEC;
                msg.order_ref = q11;
                msg.shares    = w19;
            end
            tf_types_pkg::ITCH_T_EXEC_PX: begin
                msg.kind      = tf_types_pkg::ITCH_KIND_EXEC_PX;
                msg.order_ref = q11;
                msg.shares    = w19;
                msg.printable = (b31 == 8'h59);
                msg.price     = w32;                                    // execution price
                field_ok      = (b31 == 8'h59) || (b31 == 8'h4E);       // 'Y' / 'N'
            end
            tf_types_pkg::ITCH_T_CANCEL: begin
                msg.kind      = tf_types_pkg::ITCH_KIND_CANCEL;
                msg.order_ref = q11;
                msg.shares    = w19;
            end
            tf_types_pkg::ITCH_T_DELETE: begin
                msg.kind      = tf_types_pkg::ITCH_KIND_DELETE;
                msg.order_ref = q11;
            end
            tf_types_pkg::ITCH_T_REPLACE: begin
                msg.kind          = tf_types_pkg::ITCH_KIND_REPLACE;
                msg.order_ref     = q11;
                msg.new_order_ref = q19;
                msg.shares        = w27;
                msg.price         = w31;
            end
            default: begin              // other known types; unknown ones are rejected by `known`
                is_book    = 1'b0;
                is_nonbook = 1'b1;
            end
        endcase
    end

    always_ff @(posedge clk) begin
        if (rst) begin
            dec_valid             <= 1'b0;
            dec_msg               <= '0;
            stat_decoded_cnt      <= 32'd0;
            stat_book_msg_cnt     <= 32'd0;
            stat_nonbook_cnt      <= 32'd0;
            stat_unknown_type_cnt <= 32'd0;
            stat_bad_len_cnt      <= 32'd0;
            stat_bad_field_cnt    <= 32'd0;
        end else begin
            if (fire) begin
                dec_valid <= msg_ok;
                if (msg_ok) dec_msg <= msg;
            end else if (dec_ready) begin
                dec_valid <= 1'b0;
            end
            stat_decoded_cnt      <= sat_inc(stat_decoded_cnt,      fire && msg_ok);
            stat_book_msg_cnt     <= sat_inc(stat_book_msg_cnt,     fire && msg_ok && is_book);
            stat_nonbook_cnt      <= sat_inc(stat_nonbook_cnt,      fire && msg_ok && is_nonbook);
            stat_unknown_type_cnt <= sat_inc(stat_unknown_type_cnt, fire && !known);
            stat_bad_len_cnt      <= sat_inc(stat_bad_len_cnt,      fire && known && !len_ok);
            stat_bad_field_cnt    <= sat_inc(stat_bad_field_cnt,    fire && known && len_ok && !field_ok);
        end
    end

endmodule
