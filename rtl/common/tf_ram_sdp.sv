// Vendor-portable Simple Dual-Port Synchronous RAM wrapper (1W + 1R).
// Infers sysMEM DP16KD EBR on Lattice ECP5 (Yosys) and BRAM on Xilinx Vivado.
// Read latency: 1 clock cycle (registered rd_data).
module tf_ram_sdp #(
    parameter int WIDTH     = 64,
    parameter int DEPTH     = 512,
    parameter bit INIT_ZERO = 1'b1
) (
    input  logic                     clk,
    input  logic                     wr_en,
    input  logic [$clog2(DEPTH)-1:0] wr_addr,
    input  logic [WIDTH-1:0]         wr_data,
    input  logic                     rd_en,
    input  logic [$clog2(DEPTH)-1:0] rd_addr,
    output logic [WIDTH-1:0]         rd_data
);
    localparam int ADDR_W = $clog2(DEPTH);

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
        if (wr_en) begin
            mem[wr_addr] <= wr_data;
        end
        if (rd_en) begin
            rd_data <= mem[rd_addr];
        end
    end

    // Keep unused warning clean when ADDR_W is referenced consistently
    wire _unused_ok = &{1'b0, ADDR_W[0]};

endmodule
