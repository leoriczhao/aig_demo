`timescale 1ns/1ps

module testbench;
    reg  clk;
    reg  rst_n;
    reg  ext_stall;
    reg  timer_cg_en;

    wire        trap;
    wire [31:0] mmio_result;
    wire [31:0] mmio_sig;
    wire        mmio_done;

    picorv32_soc dut (
        .clk         (clk),
        .rst_n       (rst_n),
        .ext_stall   (ext_stall),
        .timer_cg_en (timer_cg_en),
        .trap        (trap),
        .mmio_result (mmio_result),
        .mmio_sig    (mmio_sig),
        .mmio_done   (mmio_done)
    );

    // 10ns clock period (half-period = 5ns = 5000ps)
    initial begin
        clk = 1'b0;
        forever #5 clk = ~clk;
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

        repeat (4) @(negedge clk);
        rst_n <= 1'b1;

        // PicoRV32 multi-cycle RV32IM (incl. 32-cycle MUL/DIV/REM) completes full program in ~1200 cycles
        for (cycle = 0; cycle < 1300; cycle = cycle + 1) begin
            @(negedge clk);
            ext_stall   <= (cycle % 17 == 9);
            timer_cg_en <= (cycle % 4 != 0);
        end

        @(negedge clk);
        ext_stall   <= 1'b0;
        timer_cg_en <= 1'b0;
        repeat (2) @(negedge clk);
        #0.001;

        $display("[PICORV32_SOC] Done: trap=%0b done=%0b mmio_result=0x%08x (expected 0x0000d04b) mmio_sig=0x%08x",
                 trap, mmio_done, mmio_result, mmio_sig);
        if (trap !== 1'b0 || mmio_done !== 1'b1 || mmio_result !== 32'h0000_D04B) begin
            $display("[PICORV32_SOC] ERROR: RV32IM firmware check failed!");
            $fatal;
        end

`ifndef GOLDEN_VCD
        $trace_finish;
`endif
        $finish;
    end
endmodule
