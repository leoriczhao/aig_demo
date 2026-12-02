`timescale 1ps/1ps

module testbench;
    reg       clk;
    reg       rst_n;
    reg       en;
    reg [1:0] op;
    reg [7:0] din;

    wire [7:0] core0_acc;
    wire [7:0] core1_acc;
    wire [7:0] combined_out;

    hier_dual_core dut (
        .clk          (clk),
        .rst_n        (rst_n),
        .en           (en),
        .op           (op),
        .din          (din),
        .core0_acc    (core0_acc),
        .core1_acc    (core1_acc),
        .combined_out (combined_out)
    );

    initial begin
        clk = 1'b0;
        forever #5000 clk = ~clk;
    end

`ifdef GOLDEN_VCD
    initial begin
        `ifdef GOLDEN_VCD_FILE
            $dumpfile(`GOLDEN_VCD_FILE);
        `else
            $dumpfile("golden.vcd");
        `endif
        $dumpvars(0, dut);
    end
`else
    initial begin
        `ifdef TRACE_TICK_PERIOD
            $trace_init(`TRACE_SIGNAL_LIST, "testbench.clk", `TRACE_OUTPUT_FILE,
                        `TRACE_TICK_PERIOD, `TRACE_CHECKPOINT_INTERVAL);
        `else
            $trace_init(`TRACE_SIGNAL_LIST, "testbench.clk", `TRACE_OUTPUT_FILE);
        `endif
    end
`endif

    integer cycle;
    initial begin
        rst_n = 1'b0;
        en    = 1'b0;
        op    = 2'b00;
        din   = 8'h00;

        repeat (3) @(negedge clk);
        rst_n = 1'b1;
        en    = 1'b1;

        for (cycle = 0; cycle < 150; cycle = cycle + 1) begin
            @(negedge clk);
            op  = cycle[1:0];
            din = (cycle * 8'h13) ^ 8'h5A;
            en  = (cycle % 7 != 0);
        end

        @(negedge clk);
        en = 1'b0;
        repeat (2) @(negedge clk);
        #1;

`ifndef GOLDEN_VCD
        $trace_finish;
`endif
        $finish;
    end
endmodule
