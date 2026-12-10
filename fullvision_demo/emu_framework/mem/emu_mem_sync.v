/**
 * emu_framework - 统一同步读存储接口 (模拟 FPGA BRAM / URAM 后端)
 *
 * 特点:
 *   - 写操作在 posedge clk 生效
 *   - 读操作在 posedge clk 锁存 (1 拍延迟)，对应 FPGA 原生 BRAM 行为
 *   - 离线两阶段复原时作为 blackbox 切点，仅采集读端口 rdata
 */

module emu_mem_sync #(
    parameter ADDR_WIDTH = 8,
    parameter DATA_WIDTH = 32,
    parameter DEPTH      = (1 << ADDR_WIDTH)
) (
    input  wire                  clk,
    input  wire                  we,
    input  wire [ADDR_WIDTH-1:0] waddr,
    input  wire [DATA_WIDTH-1:0] wdata,
    input  wire                  re,
    input  wire [ADDR_WIDTH-1:0] raddr,
    output reg  [DATA_WIDTH-1:0] rdata
);

    reg [DATA_WIDTH-1:0] mem [0:DEPTH-1];
    integer idx;

    initial begin
        rdata = {DATA_WIDTH{1'b0}};
        for (idx = 0; idx < DEPTH; idx = idx + 1) begin
            mem[idx] = {DATA_WIDTH{1'b0}};
        end
    end

    always @(posedge clk) begin
        if (we) begin
            mem[waddr] <= wdata;
        end
        if (re) begin
            rdata <= mem[raddr];
        end
    end

endmodule
