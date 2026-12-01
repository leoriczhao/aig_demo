/**
 * emu_framework - Yosys Blackbox 接口声明桩文件
 *
 * 编译 DUT 时先读入本文件：
 *   - 阻止 Yosys 拍平/展开多后端存储和黑盒 IP
 *   - 供 cut_blackboxes Pass 识别黑盒实例与输出端口方向，将其切为 Pseudo-PI
 */

(* blackbox *)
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
    output wire [DATA_WIDTH-1:0] rdata
);
endmodule

(* blackbox *)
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
endmodule

(* blackbox *)
module emu_blackbox_mul #(
    parameter WIDTH = 16
) (
    input  wire [WIDTH-1:0]   a,
    input  wire [WIDTH-1:0]   b,
    output wire [2*WIDTH-1:0] prod
);
endmodule
