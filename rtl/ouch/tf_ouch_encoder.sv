// OUCH 5.0 Enter Order ('O') encoder (docs/architecture.md 4.10, docs/specs.md).
// Encodes tf_order_req_t into 47 bytes (6 beats on 64-bit MSB-first stream, empty appendage).
//
// Latency: beat 0 exits 1 cycle after pass_valid && pass_ready; beat 5 (tlast) exits 6 cycles after.
// UserRefNum starts at 1 and increments per accepted order. Once user_ref_q reaches 0xFFFF_FFFF,
// flag_ref_exhausted latches high and the encoder stops accepting/emitting orders so UserRefNum
// never wraps or emits 0xFFFFFFFF.
//
// Simulation only: never connects to an exchange or broker.
module tf_ouch_encoder (
    input  logic                        clk,
    input  logic                        rst,

    input  logic [7:0]                  cfg_tif,

    input  logic                        pass_valid,
    output logic                        pass_ready,
    input  tf_types_pkg::tf_order_req_t pass_req,

    output logic                        tx_valid,
    input  logic                        tx_ready,
    output logic [63:0]                 tx_tdata,
    output logic [7:0]                  tx_tkeep,
    output logic                        tx_tlast,
    output logic [31:0]                 tx_ts,
    output logic [31:0]                 tx_user_ref,
    output logic [63:0]                 tx_seq,

    output logic [31:0]                 stat_tx_order_cnt,
    output logic [31:0]                 last_user_ref,
    output logic                        flag_ref_exhausted
);
    function automatic logic [7:0] hex_ascii(input logic [3:0] nib);
        hex_ascii = (nib < 4'd10) ? (8'h30 + {4'd0, nib}) : (8'h37 + {4'd0, nib}); // '0'..'9', 'A'..'F'
    endfunction

    function automatic logic [31:0] sat_inc(input logic [31:0] cnt, input logic en);
        sat_inc = (en && (cnt != 32'hFFFF_FFFF)) ? cnt + 32'd1 : cnt;
    endfunction

    logic                        active_q;
    logic [2:0]                  beat_q;
    tf_types_pkg::tf_order_req_t req_q;
    logic [31:0]                 cur_ref_q;
    logic [7:0]                  tif_q;
    logic [31:0]                 next_ref_q;
    logic                        exhausted_q;

    // Can accept a new order when not exhausted and either idle or draining beat 5 this cycle.
    logic last_beat_fire, accept;
    assign last_beat_fire = active_q && (beat_q == 3'd5) && tx_ready;
    assign pass_ready     = !exhausted_q && (!active_q || last_beat_fire);
    assign accept         = pass_valid && pass_ready;

    logic [7:0] side_char;
    assign side_char = req_q.side ? 8'h53 : 8'h42; // 'S' / 'B'

    // Beat 0 is built combinationally from req_q/cur_ref_q/tif_q (all registered).
    always_comb begin
        tx_tkeep = 8'hFF;
        tx_tlast = 1'b0;
        case (beat_q)
            3'd0: tx_tdata = {8'h4F, cur_ref_q, side_char, req_q.qty[31:16]};
            3'd1: tx_tdata = {req_q.qty[15:0], req_q.stock_symbol[63:16]};
            3'd2: tx_tdata = {req_q.stock_symbol[15:0], 32'd0, req_q.price[31:16]};
            3'd3: tx_tdata = {req_q.price[15:0], tif_q, 8'h59, 8'h50, 8'h4E, 8'h4E, 8'h54};
            3'd4: tx_tdata = {8'h46, 32'h3030_3030,
                              hex_ascii(cur_ref_q[31:28]),
                              hex_ascii(cur_ref_q[27:24]),
                              hex_ascii(cur_ref_q[23:20])};
            default: begin
                tx_tdata = {hex_ascii(cur_ref_q[19:16]),
                            hex_ascii(cur_ref_q[15:12]),
                            hex_ascii(cur_ref_q[11:8]),
                            hex_ascii(cur_ref_q[7:4]),
                            hex_ascii(cur_ref_q[3:0]),
                            16'h0000, 8'h00};
                tx_tkeep = 8'hFE;
                tx_tlast = 1'b1;
            end
        endcase
    end

    assign tx_valid           = active_q;
    assign tx_ts              = req_q.rx_ts;
    assign tx_user_ref        = cur_ref_q;
    assign tx_seq             = req_q.seq;
    assign last_user_ref      = cur_ref_q;
    assign flag_ref_exhausted = exhausted_q;

    always_ff @(posedge clk) begin
        if (rst) begin
            active_q          <= 1'b0;
            beat_q            <= 3'd0;
            req_q             <= '0;
            cur_ref_q         <= 32'd0;
            tif_q             <= 8'h30;
            next_ref_q        <= 32'd1;
            exhausted_q       <= 1'b0;
            stat_tx_order_cnt <= 32'd0;
        end else begin
            if (accept) begin
                active_q          <= 1'b1;
                beat_q            <= 3'd0;
                req_q             <= pass_req;
                cur_ref_q         <= next_ref_q;
                tif_q             <= cfg_tif;
                stat_tx_order_cnt <= sat_inc(stat_tx_order_cnt, 1'b1);
                if (next_ref_q == 32'hFFFF_FFFE) begin
                    next_ref_q  <= 32'hFFFF_FFFF;
                    exhausted_q <= 1'b1;
                end else begin
                    next_ref_q <= next_ref_q + 32'd1;
                end
            end else if (active_q && tx_ready) begin
                if (beat_q == 3'd5) begin
                    active_q <= 1'b0;
                    beat_q   <= 3'd0;
                end else begin
                    beat_q <= beat_q + 3'd1;
                end
            end
        end
    end

    wire _unused_ok = &{1'b0, pass_req.sym_idx, req_q.sym_idx};

endmodule
