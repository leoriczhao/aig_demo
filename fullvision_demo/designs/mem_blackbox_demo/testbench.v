/**
 * Testbench for mem_blackbox_soc (Framework + DUT 验证激励)
 * 运行 ~160 个周期 (>320 个 5ns tick)，覆盖 6 个独立的 64-tick 并行窗口
 */

`timescale 1ns/1ps

module testbench;

    reg         clk;
    reg         rst_n;
    reg         cmd_valid;
    reg  [1:0]  cmd_op;
    reg  [7:0]  addr_in;
    reg  [31:0] data_in;

    wire [31:0] acc_out;
    wire [31:0] last_mix_out;
    wire        busy_out;
    wire [31:0] mix_comb_out;
    wire        acc_is_zero;

    mem_blackbox_soc dut (
        .clk          (clk),
        .rst_n        (rst_n),
        .cmd_valid    (cmd_valid),
        .cmd_op       (cmd_op),
        .addr_in      (addr_in),
        .data_in      (data_in),
        .acc_out      (acc_out),
        .last_mix_out (last_mix_out),
        .busy_out     (busy_out),
        .mix_comb_out (mix_comb_out),
        .acc_is_zero  (acc_is_zero)
    );

    // 100 MHz 时钟 (周期 10ns，对应 5ns 独立 tick)
    initial begin
        clk = 0;
        forever #5 clk = ~clk;
    end

    // VCD Golden 输出
    initial begin
`ifdef GOLDEN_VCD
        $dumpfile(`GOLDEN_VCD_FILE);
`else
        $dumpfile("mem_blackbox_soc.vcd");
`endif
        $dumpvars(0, testbench);
    end

    // VPI Trace 初始化
`ifdef TRACE_SIGNAL_LIST
    initial begin
`ifdef TRACE_TICK_PERIOD
        $trace_init(`TRACE_SIGNAL_LIST, "testbench.dut.clk", `TRACE_OUTPUT_FILE, `TRACE_TICK_PERIOD, `TRACE_CHECKPOINT_INTERVAL);
`else
        $trace_init(`TRACE_SIGNAL_LIST, "testbench.dut.clk", `TRACE_OUTPUT_FILE);
`endif
    end
`endif

    integer step;

    initial begin
        rst_n     = 0;
        cmd_valid = 0;
        cmd_op    = 2'd0;
        addr_in   = 8'd0;
        data_in   = 32'd0;

        // 复位 2 个周期
        #20;
        rst_n = 1;

        // 阶段 1: 向同步 SRAM 与异步 RF 写入 16 组初始数据
        for (step = 0; step < 16; step = step + 1) begin
            @(negedge clk);
            cmd_valid = 1;
            cmd_op    = 2'd0;
            addr_in   = step[7:0];
            data_in   = 32'h0001_0000 + (step * 32'd19) + 32'd5;
        end

        // 阶段 2: 交替执行读累加 (op=1)、黑盒乘法混洗 (op=2)、写回 SRAM (op=3)
        for (step = 0; step < 120; step = step + 1) begin
            @(negedge clk);
            cmd_valid = (step % 5 != 4);
            cmd_op    = (step % 3 == 0) ? 2'd1 :
                        (step % 3 == 1) ? 2'd2 : 2'd3;
            addr_in   = (step * 3) & 8'h0F;
            data_in   = 32'h0000_0103 * (step + 1);
        end

        // 阶段 3: 中途再触发一次复位 + 后续读写，验证多窗口内复位恢复
        @(negedge clk);
        rst_n     = 0;
        cmd_valid = 0;
        #20;
        rst_n = 1;

        for (step = 0; step < 20; step = step + 1) begin
            @(negedge clk);
            cmd_valid = 1;
            cmd_op    = (step < 8) ? 2'd0 : 2'd2;
            addr_in   = step[7:0] & 8'h0F;
            data_in   = 32'h0000_1234 + step;
        end

        @(negedge clk);
        cmd_valid = 0;
        #30;

`ifdef TRACE_SIGNAL_LIST
        $trace_finish;
`endif
        $display("mem_blackbox_soc simulation finished");
        $finish;
    end

endmodule
