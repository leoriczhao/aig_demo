/**
 * Testbench for auto_mem_soc (纯原生 RTL Golden vs 自动抽取后端 + 两阶段复原)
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
    wire [31:0] mix_reg_out;
    wire [31:0] comb_mix_out;
    wire        acc_is_zero;

    auto_mem_soc dut (
        .clk          (clk),
        .rst_n        (rst_n),
        .cmd_valid    (cmd_valid),
        .cmd_op       (cmd_op),
        .addr_in      (addr_in),
        .data_in      (data_in),
        .acc_out      (acc_out),
        .mix_reg_out  (mix_reg_out),
        .comb_mix_out (comb_mix_out),
        .acc_is_zero  (acc_is_zero)
    );

    initial begin
        clk = 0;
        forever #5 clk = ~clk;
    end

    initial begin
`ifdef GOLDEN_VCD
        $dumpfile(`GOLDEN_VCD_FILE);
`else
        $dumpfile("auto_mem_soc.vcd");
`endif
        $dumpvars(0, testbench);
    end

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

        #20;
        rst_n = 1;

        // 写入 16 组初始值
        for (step = 0; step < 16; step = step + 1) begin
            @(negedge clk);
            cmd_valid = 1;
            cmd_op    = 2'd0;
            addr_in   = step[7:0];
            data_in   = 32'h0002_0000 + (step * 32'd29) + 32'd3;
        end

        // 交替执行同步读/异步读/写回/小数组读写 (覆盖多个 64-tick 窗口)
        for (step = 0; step < 130; step = step + 1) begin
            @(negedge clk);
            cmd_valid = (step % 6 != 5);
            cmd_op    = (step % 3 == 0) ? 2'd1 :
                        (step % 3 == 1) ? 2'd2 : 2'd3;
            addr_in   = (step * 5) & 8'h0F;
            data_in   = 32'h0000_0041 * (step + 1);
        end

        // 中途异步复位再跑 20 拍
        @(negedge clk);
        rst_n     = 0;
        cmd_valid = 0;
        #20;
        rst_n = 1;

        for (step = 0; step < 20; step = step + 1) begin
            @(negedge clk);
            cmd_valid = 1;
            cmd_op    = (step < 6) ? 2'd0 : 2'd1;
            addr_in   = step[7:0] & 8'h0F;
            data_in   = 32'h0000_0777 + step;
        end

        @(negedge clk);
        cmd_valid = 0;
        #31;

`ifdef TRACE_SIGNAL_LIST
        $trace_finish;
`endif
        $display("auto_mem_soc simulation finished");
        $finish;
    end

endmodule
