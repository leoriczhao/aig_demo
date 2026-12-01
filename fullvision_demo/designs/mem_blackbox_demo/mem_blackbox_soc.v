/**
 * Memory & Blackbox Demo DUT (运行于 emu_framework 之上)
 *
 * 同时验证三类黑盒切点 (离线仅采集其读端口/输出端口):
 *   1. u_dmem (emu_mem_sync)     - 同步读 SRAM (1 拍延迟，模拟 FPGA BRAM 后端)
 *   2. u_rf   (emu_mem_async)    - 异步读 RAM  (0 拍组合读，模拟 FPGA LUTRAM 后端)
 *   3. u_mul  (emu_blackbox_mul) - 黑盒乘法 IP (模拟硬核 DSP / 加密 IP)
 */

module mem_blackbox_soc (
    input  wire        clk,
    input  wire        rst_n,
    input  wire        cmd_valid,
    input  wire [1:0]  cmd_op,      // 0: 写RF并写SRAM, 1: 读SRAM+RF累加, 2: 黑盒乘法混洗, 3: 写回SRAM
    input  wire [7:0]  addr_in,
    input  wire [31:0] data_in,

    output reg  [31:0] acc_out,
    output reg  [31:0] last_mix_out,
    output reg         busy_out,
    output wire [31:0] mix_comb_out,
    output wire        acc_is_zero
);

    // ============================================================
    // 控制与流水线寄存器 (64-tick Checkpoint 采样)
    // ============================================================
    reg [7:0]  addr_q;
    reg [31:0] data_q;
    reg [1:0]  op_q;
    reg        valid_q;

    // ============================================================
    // 组合逻辑：生成 Memory 与黑盒输入控制信号 (不采样，由 AIG 还原)
    // ============================================================
    wire        dmem_we    = cmd_valid && (cmd_op == 2'd0 || cmd_op == 2'd3);
    wire        dmem_re    = cmd_valid && (cmd_op == 2'd1 || cmd_op == 2'd2);
    wire [7:0]  dmem_waddr = addr_in;
    wire [31:0] dmem_wdata = (cmd_op == 2'd3) ? mix_comb_out : (data_in ^ 32'h0000_A55A);
    wire [7:0]  dmem_raddr = addr_in;
    wire [31:0] dmem_rdata;

    wire        rf_we      = cmd_valid && (cmd_op == 2'd0);
    wire [3:0]  rf_waddr   = addr_in[3:0];
    wire [31:0] rf_wdata   = data_in + 32'd7;
    wire [3:0]  rf_raddr   = addr_q[3:0];
    wire [31:0] rf_rdata;

    wire [15:0] mul_a      = rf_rdata[15:0];
    wire [15:0] mul_b      = dmem_rdata[15:0] ^ data_q[15:0];
    wire [31:0] mul_prod;

    // ============================================================
    // 统一接口实例化 (框架挂载实际后端，离线由 cut_blackboxes 切为 Pseudo-PI)
    // ============================================================
    emu_mem_sync #(
        .ADDR_WIDTH(8),
        .DATA_WIDTH(32),
        .DEPTH(256)
    ) u_dmem (
        .clk   (clk),
        .we    (dmem_we),
        .waddr (dmem_waddr),
        .wdata (dmem_wdata),
        .re    (dmem_re),
        .raddr (dmem_raddr),
        .rdata (dmem_rdata)
    );

    emu_mem_async #(
        .ADDR_WIDTH(4),
        .DATA_WIDTH(32),
        .DEPTH(16)
    ) u_rf (
        .clk   (clk),
        .we    (rf_we),
        .waddr (rf_waddr),
        .wdata (rf_wdata),
        .raddr (rf_raddr),
        .rdata (rf_rdata)
    );

    emu_blackbox_mul #(
        .WIDTH(16)
    ) u_mul (
        .a    (mul_a),
        .b    (mul_b),
        .prod (mul_prod)
    );

    // ============================================================
    // 下游组合逻辑 (依赖三个黑盒输出，全部由 Stage 2 AIG 离线还原)
    // ============================================================
    wire [31:0] alu_sum   = dmem_rdata + rf_rdata;
    wire [31:0] alu_xor   = dmem_rdata ^ rf_rdata;
    wire [31:0] mix_value = (op_q == 2'd2) ? (mul_prod ^ acc_out) :
                            (op_q == 2'd1) ? (alu_sum + data_q)   :
                                             (alu_xor + acc_out);

    assign mix_comb_out = mix_value;
    assign acc_is_zero  = (acc_out == 32'd0);

    // ============================================================
    // 时序逻辑 (含异步复位，综合期经 async2sync 标准化)
    // ============================================================
    always @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            addr_q       <= 8'd0;
            data_q       <= 32'd0;
            op_q         <= 2'd0;
            valid_q      <= 1'b0;
            acc_out      <= 32'd0;
            last_mix_out <= 32'd0;
            busy_out     <= 1'b0;
        end else begin
            addr_q   <= addr_in;
            data_q   <= data_in;
            op_q     <= cmd_op;
            valid_q  <= cmd_valid;
            busy_out <= valid_q;

            if (valid_q) begin
                last_mix_out <= mix_value;
                if (op_q == 2'd1) begin
                    acc_out <= acc_out + alu_sum;
                end else if (op_q == 2'd2) begin
                    acc_out <= mul_prod + {16'd0, addr_q, 8'd1};
                end else begin
                    acc_out <= acc_out ^ data_q;
                end
            end
        end
    end

endmodule
