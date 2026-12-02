`timescale 1ps/1ps

module testbench;
    reg       clk_fast;
    reg       clk_slow;
    reg       rst_n;
    reg       cg_en;
    reg [7:0] din;

    wire [7:0] fast_cnt;
    wire [7:0] neg_capture;
    wire [7:0] gated_cnt;
    wire [7:0] div_cnt;
    wire [7:0] slow_acc;
    wire [7:0] status_mix;

    multi_clock_soc dut (
        .clk_fast    (clk_fast),
        .clk_slow    (clk_slow),
        .rst_n       (rst_n),
        .cg_en       (cg_en),
        .din         (din),
        .fast_cnt    (fast_cnt),
        .neg_capture (neg_capture),
        .gated_cnt   (gated_cnt),
        .div_cnt     (div_cnt),
        .slow_acc    (slow_acc),
        .status_mix  (status_mix)
    );

    // clk_fast: 10ns period (5000ps half-period)
    initial begin
        clk_fast = 1'b0;
        forever #5000 clk_fast = ~clk_fast;
    end

    // clk_slow: 17ns period (8500ps half-period, prime/non-commensurate ratio)
    initial begin
        clk_slow = 1'b0;
        forever #8500 clk_slow = ~clk_slow;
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
            $trace_init(`TRACE_SIGNAL_LIST, "testbench.clk_fast,testbench.clk_slow",
                        `TRACE_OUTPUT_FILE, `TRACE_TICK_PERIOD, `TRACE_CHECKPOINT_INTERVAL);
        `else
            $trace_init(`TRACE_SIGNAL_LIST, "testbench.clk_fast,testbench.clk_slow",
                        `TRACE_OUTPUT_FILE);
        `endif
    end
`endif

    integer cycle;
    initial begin
        rst_n = 1'b0;
        cg_en = 1'b1;
        din   = 8'h00;

        // Hold reset long enough for clk_fast, div_clk, gclk, and clk_slow to all see active edges
        // Use NBA (<=) on negedge clk_fast to avoid delta-cycle race with negedge-triggered FFs in DUT
        repeat (5) @(negedge clk_fast);
        rst_n <= 1'b1;

        for (cycle = 0; cycle < 140; cycle = cycle + 1) begin
            @(negedge clk_fast);
            din   <= (cycle * 8'h0B) ^ 8'h3C;
            cg_en <= ((cycle % 5) != 0) && ((cycle % 5) != 1);
        end

        repeat (3) @(negedge clk_fast);
        #1;

`ifndef GOLDEN_VCD
        $trace_finish;
`endif
        $finish;
    end
endmodule
