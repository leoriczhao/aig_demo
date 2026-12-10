/* fullvision_demo: Unified Multi-Port / Byte-Enable / ROM Memory Backend (emu_framework)
 *
 * Behavioral model for memories automatically extracted by Yosys `extract_memories`:
 *   - Multi-read-port Register Files (e.g. 2R1W async read)
 *   - True Dual-Port RAMs (e.g. 2R2W) & Dual-Clock RAMs
 *   - Byte-enable / bit-masked write SRAMs (per-bit `wr_en`)
 *   - Initialized ROMs (HAS_INIT=1, INIT_DATA=...)
 *
 * Linked ONLY during RTL/emu simulation (FPGA side). Offline Stage 1/2
 * cut `rd_data` into a Pseudo-PI and have zero dependency on this file.
 */

module emu_mem_multi #(
    parameter integer ADDR_WIDTH   = 8,
    parameter integer DATA_WIDTH   = 32,
    parameter integer DEPTH        = 256,
    parameter integer NUM_WR       = 1,
    parameter integer NUM_RD       = 1,
    parameter [NUM_RD-1:0] RD_SYNC_MASK = {NUM_RD{1'b1}},
    parameter integer HAS_INIT     = 0,
    parameter [DEPTH*DATA_WIDTH-1:0] INIT_DATA = {(DEPTH*DATA_WIDTH){1'b0}}
) (
    input  wire [NUM_WR-1:0]            wr_clk,
    input  wire [NUM_WR*DATA_WIDTH-1:0] wr_en,
    input  wire [NUM_WR*ADDR_WIDTH-1:0] wr_addr,
    input  wire [NUM_WR*DATA_WIDTH-1:0] wr_data,
    input  wire [NUM_RD-1:0]            rd_clk,
    input  wire [NUM_RD-1:0]            rd_en,
    input  wire [NUM_RD*ADDR_WIDTH-1:0] rd_addr,
    output wire [NUM_RD*DATA_WIDTH-1:0] rd_data
);
    reg [DATA_WIDTH-1:0] mem [0:DEPTH-1];

    integer init_i;
    initial begin
        for (init_i = 0; init_i < DEPTH; init_i = init_i + 1) begin
            if (HAS_INIT) begin
                mem[init_i] = INIT_DATA[init_i*DATA_WIDTH +: DATA_WIDTH];
            end else begin
                mem[init_i] = {DATA_WIDTH{1'b0}};
            end
        end
    end

    genvar w;
    generate
        for (w = 0; w < NUM_WR; w = w + 1) begin : gen_wr
            wire [ADDR_WIDTH-1:0] waddr_p = wr_addr[w*ADDR_WIDTH +: ADDR_WIDTH];
            wire [DATA_WIDTH-1:0] wdata_p = wr_data[w*DATA_WIDTH +: DATA_WIDTH];
            wire [DATA_WIDTH-1:0] wen_p   = wr_en  [w*DATA_WIDTH +: DATA_WIDTH];
            integer b;
            always @(posedge wr_clk[w]) begin
                for (b = 0; b < DATA_WIDTH; b = b + 1) begin
                    if (wen_p[b]) begin
                        mem[waddr_p][b] <= wdata_p[b];
                    end
                end
            end
        end
    endgenerate

    genvar r;
    generate
        for (r = 0; r < NUM_RD; r = r + 1) begin : gen_rd
            wire [ADDR_WIDTH-1:0] raddr_p = rd_addr[r*ADDR_WIDTH +: ADDR_WIDTH];
            if (RD_SYNC_MASK[r]) begin : gen_sync
                reg [DATA_WIDTH-1:0] rdata_reg;
                initial rdata_reg = {DATA_WIDTH{1'b0}};
                always @(posedge rd_clk[r]) begin
                    if (rd_en[r]) begin
                        rdata_reg <= mem[raddr_p];
                    end
                end
                assign rd_data[r*DATA_WIDTH +: DATA_WIDTH] = rdata_reg;
            end else begin : gen_async
                assign rd_data[r*DATA_WIDTH +: DATA_WIDTH] = mem[raddr_p];
            end
        end
    endgenerate
endmodule
