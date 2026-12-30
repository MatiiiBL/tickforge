// Formal harness for tf_itch_decoder -> tf_symbol_filter:
// Proves reset rule and valid/ready payload stability on both stream outputs.
module itch_flt_formal (
    input logic                       clk,
    input logic                       rst,
    input logic                       raw_valid,
    input logic [63:0]                raw_tdata,
    input logic [7:0]                 raw_tkeep,
    input logic                       raw_tlast,
    input logic [63:0]                raw_seq,
    input logic [15:0]                raw_msg_len,
    input logic [31:0]                raw_ts,
    input logic [7:0]                 cfg_sym_en,
    input logic [7:0][63:0]           cfg_sym_name,
    input logic [7:0]                 cfg_static_locate_en,
    input logic [7:0][15:0]           cfg_static_locate,
    input logic                       cfg_assume_trading_default,
    input logic                       cmd_ready
);
    logic                       raw_ready, dec_valid, dec_ready, cmd_valid;
    tf_types_pkg::tf_itch_msg_t dec_msg;
    tf_types_pkg::tf_book_cmd_t cmd_msg;
    logic [31:0]                d0, d1, d2, d3, d4, d5, f0, f1, f2;
    logic [7:0]                 loc_v, halted, last_ev;

    tf_itch_decoder u_dec (
        .clk(clk), .rst(rst),
        .raw_valid(raw_valid), .raw_ready(raw_ready),
        .raw_tdata(raw_tdata), .raw_tkeep(raw_tkeep), .raw_tlast(raw_tlast),
        .raw_seq(raw_seq), .raw_msg_len(raw_msg_len), .raw_ts(raw_ts),
        .dec_valid(dec_valid), .dec_ready(dec_ready), .dec_msg(dec_msg),
        .stat_decoded_cnt(d0), .stat_book_msg_cnt(d1), .stat_nonbook_cnt(d2),
        .stat_unknown_type_cnt(d3), .stat_bad_len_cnt(d4), .stat_bad_field_cnt(d5)
    );

    tf_symbol_filter u_flt (
        .clk(clk), .rst(rst),
        .cfg_sym_en(cfg_sym_en), .cfg_sym_name(cfg_sym_name),
        .cfg_static_locate_en(cfg_static_locate_en), .cfg_static_locate(cfg_static_locate),
        .cfg_assume_trading_default(cfg_assume_trading_default),
        .dec_valid(dec_valid), .dec_ready(dec_ready), .dec_msg(dec_msg),
        .cmd_valid(cmd_valid), .cmd_ready(cmd_ready), .cmd_msg(cmd_msg),
        .stat_pass_cnt(f0), .stat_filtered_cnt(f1), .stat_dir_bind_cnt(f2),
        .sym_locate_valid(loc_v), .sym_halted(halted), .last_sys_event(last_ev)
    );

    logic f_past_valid = 1'b0;
    always_ff @(posedge clk) f_past_valid <= 1'b1;
    always_comb if (!f_past_valid) assume (rst);

    always_ff @(posedge clk) begin
        if (f_past_valid && $past(rst)) begin
            assert (!dec_valid);
            assert (!cmd_valid);
        end
        if (f_past_valid && !$past(rst) && !rst) begin
            if ($past(dec_valid && !dec_ready)) begin
                assert (dec_valid);
                assert (dec_msg == $past(dec_msg));
            end
            if ($past(cmd_valid && !cmd_ready)) begin
                assert (cmd_valid);
                assert (cmd_msg == $past(cmd_msg));
            end
        end
        if (!rst) begin
            cover (dec_valid && dec_ready);
            cover (cmd_valid && cmd_ready);
            cover (f2 != 32'd0); // 'R' directory bind observed
        end
    end
endmodule
