`timescale 1ps/1ps

module testbench;
    reg         clk;
    reg         rst_n;
    reg         rf_we;
    reg  [4:0]  rf_waddr;
    reg  [31:0] rf_wdata;
    reg  [4:0]  rf_raddr0;
    reg  [4:0]  rf_raddr1;
    reg  [3:0]  sram_wstrb;
    reg         sram_re;
    reg  [5:0]  sram_addr;
    reg  [31:0] sram_wdata;
    reg  [5:0]  rom_addr;
    reg         dsp_en;

    wire [31:0] final_acc;
    wire [31:0] sram_rdata_out;
    wire [31:0] dsp_out;

    soc_top dut (
        .clk            (clk),
        .rst_n          (rst_n),
        .rf_we          (rf_we),
        .rf_waddr       (rf_waddr),
        .rf_wdata       (rf_wdata),
        .rf_raddr0      (rf_raddr0),
        .rf_raddr1      (rf_raddr1),
        .sram_wstrb     (sram_wstrb),
        .sram_re        (sram_re),
        .sram_addr      (sram_addr),
        .sram_wdata     (sram_wdata),
        .rom_addr       (rom_addr),
        .dsp_en         (dsp_en),
        .final_acc      (final_acc),
        .sram_rdata_out (sram_rdata_out),
        .dsp_out        (dsp_out)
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
        rst_n      = 1'b0;
        rf_we      = 1'b0;
        rf_waddr   = 5'd0;
        rf_wdata   = 32'd0;
        rf_raddr0  = 5'd0;
        rf_raddr1  = 5'd1;
        sram_wstrb = 4'b0000;
        sram_re    = 1'b0;
        sram_addr  = 6'd0;
        sram_wdata = 32'd0;
        rom_addr   = 6'd0;
        dsp_en     = 1'b0;

        repeat (3) @(negedge clk);
        rst_n = 1'b1;

        // Phase 1: populate RegFile and Byte-Enable SRAM (partial & full byte writes)
        for (cycle = 0; cycle < 64; cycle = cycle + 1) begin
            @(negedge clk);
            rf_we      = 1'b1;
            rf_waddr   = cycle[4:0];
            rf_wdata   = 32'h1000_0000 + (cycle * 32'h0001_0203);
            rf_raddr0  = (cycle > 0) ? (cycle - 1) & 5'h1F : 5'd0;
            rf_raddr1  = (cycle > 2) ? (cycle - 2) & 5'h1F : 5'd0;
            sram_wstrb = (cycle % 4 == 0) ? 4'b1111 :
                         (cycle % 4 == 1) ? 4'b0011 :
                         (cycle % 4 == 2) ? 4'b1100 : 4'b0101;
            sram_re    = (cycle % 2 == 0);
            sram_addr  = cycle[5:0];
            sram_wdata = 32'hA500_0000 ^ (cycle * 32'h0102_0305);
            rom_addr   = cycle[5:0];
            dsp_en     = (cycle >= 4);
        end

        // Phase 2: read back all byte-masked SRAM entries + dual-port RF + ROM + DSP MAC
        for (cycle = 0; cycle < 100; cycle = cycle + 1) begin
            @(negedge clk);
            rf_we      = (cycle % 3 == 0);
            rf_waddr   = (cycle * 3) & 5'h1F;
            rf_wdata   = 32'hCAFE_0000 ^ (cycle * 32'h0007_0005);
            rf_raddr0  = (cycle * 5) & 5'h1F;
            rf_raddr1  = (cycle * 7 + 1) & 5'h1F;
            sram_wstrb = (cycle % 5 == 0) ? (4'b0001 << (cycle % 4)) : 4'b0000;
            sram_re    = 1'b1;
            sram_addr  = cycle[5:0];
            sram_wdata = 32'h55AA_1234 + cycle;
            rom_addr   = (cycle * 3) & 6'h3F;
            dsp_en     = 1'b1;
        end

        @(negedge clk);
        rf_we      = 1'b0;
        sram_wstrb = 4'b0000;
        sram_re    = 1'b0;
        dsp_en     = 1'b0;
        repeat (2) @(negedge clk);
        #1;

`ifndef GOLDEN_VCD
        $trace_finish;
`endif
        $finish;
    end
endmodule
