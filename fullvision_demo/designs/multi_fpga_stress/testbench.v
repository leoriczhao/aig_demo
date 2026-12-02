`timescale 1ps/1ps

module testbench;
    reg       clk;
    reg       rst_n;
    reg       en;
    reg       cg_en;
    reg       arb_mask;
    reg [7:0] din;
    reg       mem_we;
    reg       mem_re;
    reg [5:0] mem_addr;

    wire [7:0] reg_b;
    wire [7:0] gated_cnt;
    wire [7:0] mem_sum;
    wire [7:0] top_summary;

    multi_fpga_stress dut (
        .clk         (clk),
        .rst_n       (rst_n),
        .en          (en),
        .cg_en       (cg_en),
        .arb_mask    (arb_mask),
        .din         (din),
        .mem_we      (mem_we),
        .mem_re      (mem_re),
        .mem_addr    (mem_addr),
        .reg_b       (reg_b),
        .gated_cnt   (gated_cnt),
        .mem_sum     (mem_sum),
        .top_summary (top_summary)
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
        rst_n    = 1'b0;
        en       = 1'b0;
        cg_en    = 1'b0;
        arb_mask = 1'b0;
        din      = 8'h00;
        mem_we   = 1'b0;
        mem_re   = 1'b0;
        mem_addr = 6'h00;

        repeat (3) @(negedge clk);
        rst_n = 1'b1;
        en    = 1'b1;

        // Pre-populate first 16 SRAM addresses so reads return deterministic non-X data
        // Use non-blocking assignments (NBA) to avoid active-region race with negedge-clocked cg_en_q
        for (cycle = 0; cycle < 16; cycle = cycle + 1) begin
            @(negedge clk);
            din      <= (cycle * 8'h17) ^ 8'h33;
            arb_mask <= cycle[0];
            cg_en    <= (cycle % 3 == 0);
            mem_we   <= 1'b1;
            mem_re   <= 1'b0;
            mem_addr <= cycle[5:0];
        end

        // Main stress phase: reads, writes, gated clock toggles, handshake toggles
        for (cycle = 0; cycle < 140; cycle = cycle + 1) begin
            @(negedge clk);
            din      <= (cycle * 8'h29) ^ 8'h6B;
            en       <= (cycle % 9 != 0);
            cg_en    <= (cycle % 4 < 2);
            arb_mask <= (cycle % 5 != 0);
            mem_we   <= (cycle % 3 == 0);
            mem_re   <= (cycle % 3 != 0);
            mem_addr <= cycle[3:0];
        end

        @(negedge clk);
        en     <= 1'b0;
        cg_en  <= 1'b0;
        mem_we <= 1'b0;
        mem_re <= 1'b0;
        repeat (2) @(negedge clk);
        #1;

`ifndef GOLDEN_VCD
        $trace_finish;
`endif
        $finish;
    end
endmodule
