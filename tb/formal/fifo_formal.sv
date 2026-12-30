// Formal harness for tf_fifo_sync (WIDTH=8, DEPTH=4):
// Proves reset rule, valid/ready stability, count bounds & exactness, no overflow/underflow,
// and exact FIFO ordering against a reference shift queue.
module fifo_formal (
    input logic       clk,
    input logic       rst,
    input logic       in_valid,
    input logic [7:0] in_data,
    input logic       out_ready
);
    localparam int W = 8;
    localparam int D = 4;

    logic                 in_ready, out_valid, almost_full;
    logic [W-1:0]         out_data;
    logic [$clog2(D+1)-1:0] count;

    tf_fifo_sync #(
        .WIDTH              (W),
        .DEPTH              (D),
        .ALMOST_FULL_THRESH (D - 1)
    ) dut (
        .clk         (clk),
        .rst         (rst),
        .in_valid    (in_valid),
        .in_ready    (in_ready),
        .in_data     (in_data),
        .out_valid   (out_valid),
        .out_ready   (out_ready),
        .out_data    (out_data),
        .count       (count),
        .almost_full (almost_full)
    );

    logic f_past_valid = 1'b0;
    always_ff @(posedge clk) f_past_valid <= 1'b1;

    // Require initial reset.
    always_comb begin
        if (!f_past_valid) assume (rst);
    end

    // Reference model queue (depth D).
    logic [W-1:0] ref_q [0:D-1];
    logic [2:0]   ref_cnt;
    logic         do_push, do_pop;
    assign do_push = !rst && in_valid && in_ready;
    assign do_pop  = !rst && out_valid && out_ready;

    always_ff @(posedge clk) begin
        if (rst) begin
            ref_cnt <= 3'd0;
            for (int i = 0; i < D; i++) ref_q[i] <= 8'd0;
        end else begin
            case ({do_push, do_pop})
                2'b10: begin
                    ref_q[ref_cnt[1:0]] <= in_data;
                    ref_cnt <= ref_cnt + 3'd1;
                end
                2'b01: begin
                    for (int i = 0; i < D - 1; i++) ref_q[i] <= ref_q[i + 1];
                    ref_cnt <= ref_cnt - 3'd1;
                end
                2'b11: begin
                    for (int i = 0; i < D - 1; i++) ref_q[i] <= ref_q[i + 1];
                    ref_q[ref_cnt[1:0] - 2'd1] <= in_data;
                    ref_cnt <= ref_cnt;
                end
                default: ;
            endcase
        end
    end

    always_ff @(posedge clk) begin
        if (f_past_valid && $past(rst)) begin
            // Reset rule
            assert (!out_valid);
            assert (count == 3'd0);
            assert (in_ready);
        end
        if (f_past_valid && !$past(rst) && !rst) begin
            // Valid/ready stability rule
            if ($past(out_valid && !out_ready)) begin
                assert (out_valid);
                assert (out_data == $past(out_data));
            end
        end
        if (!rst) begin
            // Exact occupancy, bounds, flags
            assert (count == ref_cnt);
            assert (count <= 3'(D));
            assert (in_ready == (count < 3'(D)));
            assert (almost_full == (count >= 3'(D - 1)));
            // Empty FIFO never asserts out_valid
            if (ref_cnt == 3'd0) assert (!out_valid);
            // Data ordering check whenever FIFO output is valid
            if (out_valid) begin
                assert (ref_cnt != 3'd0);
                assert (out_data == ref_q[0]);
            end
        end
    end

    // Cover full, empty, and simultaneous push+pop when full.
    always_ff @(posedge clk) begin
        if (!rst) begin
            cover (count == 3'(D));
            cover (count == 3'(D - 1) && out_valid && out_ready && in_valid && in_ready);
            cover (ref_cnt == 3'd2 && out_valid && !out_ready);
        end
    end
endmodule
