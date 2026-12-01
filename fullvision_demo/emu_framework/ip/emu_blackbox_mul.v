/**
 * emu_framework - 黑盒 IP 示例 (模拟 FPGA DSP 硬核 / 第三方加密 IP)
 *
 * 特点:
 *   - 内部实现在离线复原阶段不可见，仅通过输出端口 prod 采集还原下游逻辑
 */

module emu_blackbox_mul #(
    parameter WIDTH = 16
) (
    input  wire [WIDTH-1:0]   a,
    input  wire [WIDTH-1:0]   b,
    output wire [2*WIDTH-1:0] prod
);

    assign prod = a * b;

endmodule
