/**
 * Auto Memory Extraction Demo - 纯原生 RTL (完全不引用任何 emu_framework 模块!)
 *
 * 包含三块原生 Verilog 数组，验证编译器自动识别与分流：
 *   1. dmem [0:255] (8192 bits, 同步读)  -> 自动抽为 emu_mem_sync (BRAM 后端)
 *   2. rf   [0:15]  (512  bits, 异步读)  -> 自动抽为 emu_mem_async (LUTRAM 后端)
 *   3. tiny [0:3]   (32   bits, 小数组)  -> 低于阈值 (256b)，自动回退为普通 DFF
 */

module auto_mem_soc (
    input  wire        clk,
    input  wire        rst_n,
    input  wire        cmd_valid,
    input  wire [1:0]  cmd_op,     // 0: 写 dmem+rf+tiny, 1: 读累加, 2: 异或混洗, 3: 写回 dmem
    input  wire [7:0]  addr_in,
    input  wire [31:0] data_in,

    output reg  [31:0] acc_out,
    output reg  [31:0] mix_reg_out,
    output wire [31:0] comb_mix_out,
    output wire        acc_is_zero
);

    // ============================================================
    // 原生 Verilog 存储数组 (零框架代码)
    // ============================================================
    reg [31:0] dmem [0:255];
    reg [31:0] rf   [0:15];
    reg [7:0]  tiny [0:3];

    integer idx;
    initial begin
        for (idx = 0; idx < 256; idx = idx + 1) dmem[idx] = 32'd0;
        for (idx = 0; idx < 16;  idx = idx + 1) rf[idx]   = 32'd0;
        for (idx = 0; idx < 4;   idx = idx + 1) tiny[idx] = 8'd0;
        dmem_rdata = 32'd0;
    end

    // 流水线寄存器
    reg [7:0]  addr_q;
    reg [31:0] data_q;
    reg [1:0]  op_q;
    reg        valid_q;

    // 存储控制与数据路径 (组合逻辑，不采样，离线由 Stage 2 AIG 还原)
    wire        dmem_we    = cmd_valid && (cmd_op == 2'd0 || cmd_op == 2'd3);
    wire        dmem_re    = cmd_valid && (cmd_op == 2'd1 || cmd_op == 2'd2);
    wire [7:0]  dmem_waddr = addr_in;
    wire [31:0] dmem_wdata = (cmd_op == 2'd3) ? comb_mix_out : (data_in ^ 32'h0000_5AA5);
    wire [7:0]  dmem_raddr = addr_in;
    reg  [31:0] dmem_rdata;

    wire        rf_we      = cmd_valid && (cmd_op == 2'd0);
    wire [3:0]  rf_waddr   = addr_in[3:0];
    wire [31:0] rf_wdata   = data_in + 32'd11;
    wire [3:0]  rf_raddr   = addr_q[3:0];
    wire [31:0] rf_rdata   = rf[rf_raddr];

    wire        tiny_we    = cmd_valid && (cmd_op == 2'd0);
    wire [1:0]  tiny_waddr = addr_in[1:0];
    wire [7:0]  tiny_wdata = data_in[7:0] ^ 8'h3C;
    wire [7:0]  tiny_rdata = tiny[addr_q[1:0]];

    // 同步读 SRAM (1 拍延迟)
    always @(posedge clk) begin
        if (dmem_we) begin
            dmem[dmem_waddr] <= dmem_wdata;
        end
        if (dmem_re) begin
            dmem_rdata <= dmem[dmem_raddr];
        end
    end

    // 异步读 RF (写同步、读组合)
    always @(posedge clk) begin
        if (rf_we) begin
            rf[rf_waddr] <= rf_wdata;
        end
    end

    // 小数组 (低于自动抽取阈值，由 memory_map 展开为普通 DFF)
    always @(posedge clk) begin
        if (tiny_we) begin
            tiny[tiny_waddr] <= tiny_wdata;
        end
    end

    // 下游组合逻辑
    wire [31:0] alu_sum   = dmem_rdata + rf_rdata;
    wire [31:0] alu_xor   = dmem_rdata ^ rf_rdata ^ {24'd0, tiny_rdata};
    wire [31:0] mix_value = (op_q == 2'd1) ? (alu_sum + data_q) :
                            (op_q == 2'd2) ? (alu_xor + acc_out) :
                                             (rf_rdata ^ acc_out);

    assign comb_mix_out = mix_value;
    assign acc_is_zero  = (acc_out == 32'd0);

    // 主时序逻辑 (带异步复位)
    always @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            addr_q      <= 8'd0;
            data_q      <= 32'd0;
            op_q        <= 2'd0;
            valid_q     <= 1'b0;
            acc_out     <= 32'd0;
            mix_reg_out <= 32'd0;
        end else begin
            addr_q  <= addr_in;
            data_q  <= data_in;
            op_q    <= cmd_op;
            valid_q <= cmd_valid;

            if (valid_q) begin
                mix_reg_out <= mix_value;
                if (op_q == 2'd1) begin
                    acc_out <= acc_out + alu_sum;
                end else if (op_q == 2'd2) begin
                    acc_out <= acc_out ^ alu_xor;
                end else begin
                    acc_out <= acc_out + {24'd0, tiny_rdata};
                end
            end
        end
    end

endmodule
