/**
 * emu_framework - 统一异步读存储接口 (模拟 FPGA LUTRAM / 寄存器堆后端)
 *
 * 特点:
 *   - 写操作在 posedge clk 生效
 *   - 读操作为 0 拍组合读，对应 FPGA 分布式 LUTRAM 行为
 *   - 离线两阶段复原时作为 blackbox 切点，仅采集读端口 rdata
 */

module emu_mem_async #(
    parameter ADDR_WIDTH = 4,
    parameter DATA_WIDTH = 32,
    parameter DEPTH      = (1 << ADDR_WIDTH)
) (
    input  wire                  clk,
    input  wire                  we,
    input  wire [ADDR_WIDTH-1:0] waddr,
    input  wire [DATA_WIDTH-1:0] wdata,
    input  wire [ADDR_WIDTH-1:0] raddr,
    output wire [DATA_WIDTH-1:0] rdata
);

    reg [DATA_WIDTH-1:0] mem [0:DEPTH-1];
    integer idx;

    initial begin
        for (idx = 0; idx < DEPTH; idx = idx + 1) begin
            mem[idx] = {DATA_WIDTH{1'b0}};
        end
    end

    always @(posedge clk) begin
        if (we) begin
            mem[waddr] <= wdata;
        end
    end

    assign rdata = mem[raddr];

endmodule
