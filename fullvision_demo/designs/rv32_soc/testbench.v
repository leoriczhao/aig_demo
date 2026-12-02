`timescale 1ps/1ps

module testbench;
    reg        clk;
    reg        rst_n;
    reg        ext_stall;
    reg        timer_cg_en;

    wire [31:0] pc_out;
    wire [31:0] mmio_sum;
    wire [31:0] mmio_sig;

    rv32_soc dut (
        .clk         (clk),
        .rst_n       (rst_n),
        .ext_stall   (ext_stall),
        .timer_cg_en (timer_cg_en),
        .pc_out      (pc_out),
        .mmio_sum    (mmio_sum),
        .mmio_sig    (mmio_sig)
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
        rst_n       = 1'b0;
        ext_stall   = 1'b0;
        timer_cg_en = 1'b0;

        repeat (3) @(negedge clk);
        rst_n <= 1'b1;

        // Run ~260 CPU cycles (completes 2 full Fibonacci + SRAM readback + MMIO loops)
        for (cycle = 0; cycle < 260; cycle = cycle + 1) begin
            @(negedge clk);
            // Exercise bus handshake backpressure & gated clock enable toggles (NBA to avoid negedge race)
            ext_stall   <= (cycle % 11 == 5);
            timer_cg_en <= (cycle % 4 != 0);
        end

        @(negedge clk);
        ext_stall   <= 1'b0;
        timer_cg_en <= 1'b0;
        repeat (2) @(negedge clk);
        #1;

        $display("[RV32_SOC] Done: pc=0x%08x mmio_sum=%0d (expected 88) mmio_sig=0x%08x",
                 pc_out, mmio_sum, mmio_sig);
        if (mmio_sum !== 32'd88) begin
            $display("[RV32_SOC] ERROR: Fibonacci sum mismatch! got=%0d expected=88", mmio_sum);
            $fatal;
        end

`ifndef GOLDEN_VCD
        $trace_finish;
`endif
        $finish;
    end
endmodule
