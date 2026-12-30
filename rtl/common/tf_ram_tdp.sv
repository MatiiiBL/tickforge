// Vendor-portable True Dual-Port Synchronous RAM wrapper (2 x R/W).
// Infers sysMEM DP16KD EBR on Lattice ECP5 (Yosys) and BRAM on Xilinx Vivado.
// Read latency: 1 clock cycle on each port.
module tf_ram_tdp #(
    parameter int WIDTH     = 64,
    parameter int DEPTH     = 512,
    parameter bit INIT_ZERO = 1'b1
) (
    input  logic                     clk,
    input  logic                     a_en,
    input  logic                     a_wr,
    input  logic [$clog2(DEPTH)-1:0] a_addr,
    input  logic [WIDTH-1:0]         a_wdata,
    output logic [WIDTH-1:0]         a_rdata,
    input  logic                     b_en,
    input  logic                     b_wr,
    input  logic [$clog2(DEPTH)-1:0] b_addr,
    input  logic [WIDTH-1:0]         b_wdata,
    output logic [WIDTH-1:0]         b_rdata
);
    (* ram_style = "block" *)
    logic [WIDTH-1:0] mem [0:DEPTH-1];

    generate
        if (INIT_ZERO) begin : gen_init_zero
            integer i;
            initial begin
                for (i = 0; i < DEPTH; i = i + 1) begin
                    mem[i] = '0;
                end
            end
        end
    endgenerate

    always_ff @(posedge clk) begin
        if (a_en) begin
            if (a_wr) begin
                mem[a_addr] <= a_wdata;
            end
            a_rdata <= mem[a_addr];
        end
    end

    always_ff @(posedge clk) begin
        if (b_en) begin
            if (b_wr) begin
                mem[b_addr] <= b_wdata;
            end
            b_rdata <= mem[b_addr];
        end
    end

endmodule
