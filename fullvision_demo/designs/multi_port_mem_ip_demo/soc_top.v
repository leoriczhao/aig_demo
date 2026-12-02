/* fullvision_demo: Multi-Port Memory (2R1W RegFile + Byte-Enable SRAM + Init ROM)
 *                  + Submodule Blackbox IP (dsp_mac_ip) SoC Demo
 *
 * Exercises:
 *   1. Plain RTL 2R1W async-read Register File (32x32 = 1024b) -> emu_mem_multi
 *   2. Plain RTL Byte-Enable (4-bit wstrb) sync-read SRAM (64x32 = 2048b) -> emu_mem_multi
 *   3. Plain RTL Initialized sync-read ROM (64x16 = 1024b) -> emu_mem_multi (HAS_INIT=1)
 *   4. Hard Blackbox IP `dsp_mac_ip` instantiated inside submodule `u_exec` -> Pseudo-PI cut
 */

module exec_stage (
    input  wire        clk,
    input  wire        rst_n,
    input  wire        en,
    input  wire [31:0] rs1_val,
    input  wire [31:0] rs2_val,
    input  wire [15:0] rom_coeff,
    output wire [31:0] dsp_result,
    output wire [31:0] exec_mix
);
    wire [15:0] op_a = rs1_val[15:0] ^ rom_coeff;
    wire [15:0] op_b = rs2_val[15:0] + 16'h0003;

    dsp_mac_ip u_dsp (
        .clk     (clk),
        .rst_n   (rst_n),
        .en      (en),
        .a       (op_a),
        .b       (op_b),
        .mac_out (dsp_result)
    );

    assign exec_mix = dsp_result ^ (rs1_val + rs2_val);
endmodule

module soc_top (
    input  wire        clk,
    input  wire        rst_n,
    input  wire        rf_we,
    input  wire [4:0]  rf_waddr,
    input  wire [31:0] rf_wdata,
    input  wire [4:0]  rf_raddr0,
    input  wire [4:0]  rf_raddr1,
    input  wire [3:0]  sram_wstrb,
    input  wire        sram_re,
    input  wire [5:0]  sram_addr,
    input  wire [31:0] sram_wdata,
    input  wire [5:0]  rom_addr,
    input  wire        dsp_en,
    output reg  [31:0] final_acc,
    output wire [31:0] sram_rdata_out,
    output wire [31:0] dsp_out
);
    // 1. Plain RTL 2R1W async-read Register File (32 x 32 = 1024 bits)
    reg [31:0] rf [0:31];
    integer i;
    initial begin
        for (i = 0; i < 32; i = i + 1) begin
            rf[i] = 32'h0000_0000;
        end
    end
    always @(posedge clk) begin
        if (rf_we) begin
            rf[rf_waddr] <= rf_wdata;
        end
    end
    wire [31:0] rs1_val = rf[rf_raddr0];
    wire [31:0] rs2_val = rf[rf_raddr1];

    // 2. Plain RTL Byte-Enable (4-bit wstrb) sync-read SRAM (64 x 32 = 2048 bits)
    reg [31:0] sram [0:63];
    reg [31:0] sram_rdata;
    integer j;
    initial begin
        sram_rdata = 32'h0000_0000;
        for (j = 0; j < 64; j = j + 1) begin
            sram[j] = 32'h0000_0000;
        end
    end
    always @(posedge clk) begin
        if (sram_wstrb[0]) sram[sram_addr][7:0]   <= sram_wdata[7:0];
        if (sram_wstrb[1]) sram[sram_addr][15:8]  <= sram_wdata[15:8];
        if (sram_wstrb[2]) sram[sram_addr][23:16] <= sram_wdata[23:16];
        if (sram_wstrb[3]) sram[sram_addr][31:24] <= sram_wdata[31:24];
        if (sram_re)       sram_rdata             <= sram[sram_addr];
    end
    assign sram_rdata_out = sram_rdata;

    // 3. Plain RTL Initialized sync-read ROM (64 x 16 = 1024 bits, 0 write ports)
    reg [15:0] coeff_rom [0:63];
    reg [15:0] rom_rdata;
    integer k;
    initial begin
        rom_rdata = 16'h0000;
        for (k = 0; k < 64; k = k + 1) begin
            coeff_rom[k] = (k * 16'h0103) ^ 16'h5A5A;
        end
    end
    always @(posedge clk) begin
        rom_rdata <= coeff_rom[rom_addr];
    end

    // 4. Submodule containing general Blackbox IP
    wire [31:0] exec_mix;
    exec_stage u_exec (
        .clk        (clk),
        .rst_n      (rst_n),
        .en         (dsp_en),
        .rs1_val    (rs1_val),
        .rs2_val    (rs2_val),
        .rom_coeff  (rom_rdata),
        .dsp_result (dsp_out),
        .exec_mix   (exec_mix)
    );

    wire [31:0] comb_total = exec_mix ^ sram_rdata;

    always @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            final_acc <= 32'h0000_0000;
        end else begin
            final_acc <= final_acc + comb_total;
        end
    end
endmodule
