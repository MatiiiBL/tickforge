// Synchronous FWFT (First-Word Fall-Through) FIFO wrapping tf_ram_sdp.
// Uses one unified valid/ready stream interface on input and output.
// out_valid does NOT depend combinationally on out_ready.
// in_ready does NOT depend combinationally on in_valid.
// Read-during-write same-address hazard is avoided by tracking an explicit
// 1-entry FWFT output register with bypass when the output stage is empty.
module tf_fifo_sync #(
    parameter int WIDTH              = 64,
    parameter int DEPTH              = 512, // must be power of 2, >= 4
    parameter int ALMOST_FULL_THRESH = DEPTH - 4
) (
    input  logic                     clk,
    input  logic                     rst,

    input  logic                     in_valid,
    output logic                     in_ready,
    input  logic [WIDTH-1:0]         in_data,

    output logic                     out_valid,
    input  logic                     out_ready,
    output logic [WIDTH-1:0]         out_data,

    output logic [$clog2(DEPTH+1)-1:0] count,
    output logic                     almost_full
);
    localparam int ADDR_W = $clog2(DEPTH);
    localparam int CNT_W  = $clog2(DEPTH + 1);

    // Backing RAM holds entries behind the 1-entry FWFT output register.
    // Total capacity = DEPTH entries in RAM + 0 extra (in_ready drops at count == DEPTH)
    // Wait: keeping total capacity strictly DEPTH guarantees count in [0, DEPTH].
    logic [ADDR_W-1:0] wr_ptr_q, rd_ptr_q;
    logic [CNT_W-1:0]  ram_cnt_q;   // entries stored in RAM (not yet popped into out_reg or prefetch)
    logic              pref_valid_q; // RAM read in flight -> valid next cycle?
    logic              out_valid_q;
    logic [WIDTH-1:0]  out_data_q;

    // A 1-entry skid register captures a RAM read response if out_reg is still occupied.
    logic              skid_valid_q;
    logic [WIDTH-1:0]  skid_data_q;

    logic [WIDTH-1:0]  ram_rd_data;
    logic              ram_wr_en;
    logic              ram_rd_en;

    // Total occupancy = out_valid_q + skid_valid_q + pref_valid_q + ram_cnt_q
    logic [CNT_W-1:0]  total_cnt;
    assign total_cnt = {{(CNT_W-1){1'b0}}, out_valid_q}
                     + {{(CNT_W-1){1'b0}}, skid_valid_q}
                     + {{(CNT_W-1){1'b0}}, pref_valid_q}
                     + ram_cnt_q;

    assign count       = total_cnt;
    assign in_ready    = (total_cnt < CNT_W'(DEPTH));
    assign almost_full = (total_cnt >= CNT_W'(ALMOST_FULL_THRESH));
    assign out_valid   = out_valid_q;
    assign out_data    = out_data_q;

    logic do_push, do_pop;
    assign do_push = in_valid && in_ready;
    assign do_pop  = out_valid_q && out_ready;

    // Determine whether out_reg needs a new entry after this clock edge.
    logic out_will_be_empty;
    assign out_will_be_empty = !out_valid_q || do_pop;

    // Bypass input directly into out_reg when nothing older is waiting.
    logic bypass_to_out;
    assign bypass_to_out = do_push && out_will_be_empty
                         && !skid_valid_q && !pref_valid_q && (ram_cnt_q == '0);

    // Issue a RAM read whenever RAM has data and skid+pref won't both be occupied.
    // Specifically, only read when !skid_valid_q && (!pref_valid_q || out_will_be_empty).
    assign ram_rd_en = (ram_cnt_q != '0) && !skid_valid_q && (!pref_valid_q || out_will_be_empty);
    assign ram_wr_en = do_push && !bypass_to_out;

    tf_ram_sdp #(
        .WIDTH     (WIDTH),
        .DEPTH     (DEPTH),
        .INIT_ZERO (1'b0)
    ) u_ram (
        .clk     (clk),
        .wr_en   (ram_wr_en),
        .wr_addr (wr_ptr_q),
        .wr_data (in_data),
        .rd_en   (ram_rd_en),
        .rd_addr (rd_ptr_q),
        .rd_data (ram_rd_data)
    );

    always_ff @(posedge clk) begin
        if (rst) begin
            wr_ptr_q     <= '0;
            rd_ptr_q     <= '0;
            ram_cnt_q    <= '0;
            pref_valid_q <= 1'b0;
            skid_valid_q <= 1'b0;
            skid_data_q  <= '0;
            out_valid_q  <= 1'b0;
            out_data_q   <= '0;
        end else begin
            // Write pointer and RAM count
            if (ram_wr_en) begin
                wr_ptr_q <= wr_ptr_q + ADDR_W'(1);
            end
            if (ram_rd_en) begin
                rd_ptr_q <= rd_ptr_q + ADDR_W'(1);
            end
            case ({ram_wr_en, ram_rd_en})
                2'b10: ram_cnt_q <= ram_cnt_q + CNT_W'(1);
                2'b01: ram_cnt_q <= ram_cnt_q - CNT_W'(1);
                default: ram_cnt_q <= ram_cnt_q;
            endcase

            // Pipeline advance: pref_valid_q tracks whether ram_rd_data holds a fresh word this cycle.
            pref_valid_q <= ram_rd_en;

            if (out_will_be_empty) begin
                if (skid_valid_q) begin
                    // Drain skid first (oldest)
                    out_valid_q <= 1'b1;
                    out_data_q  <= skid_data_q;
                    if (pref_valid_q) begin
                        // Move newly arrived RAM word into skid
                        skid_valid_q <= 1'b1;
                        skid_data_q  <= ram_rd_data;
                    end else begin
                        skid_valid_q <= 1'b0;
                    end
                end else if (pref_valid_q) begin
                    // Move newly arrived RAM word directly to output
                    out_valid_q  <= 1'b1;
                    out_data_q   <= ram_rd_data;
                    skid_valid_q <= 1'b0;
                end else if (bypass_to_out) begin
                    out_valid_q  <= 1'b1;
                    out_data_q   <= in_data;
                    skid_valid_q <= 1'b0;
                end else begin
                    out_valid_q  <= 1'b0;
                end
            end else begin
                // out_reg holds its current word; stash arriving RAM word in skid
                if (pref_valid_q) begin
                    skid_valid_q <= 1'b1;
                    skid_data_q  <= ram_rd_data;
                end
            end
        end
    end

endmodule
