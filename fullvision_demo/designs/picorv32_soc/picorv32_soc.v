/* fullvision_demo: Real Open-Source PicoRV32 (RV32IM) Modular SoC Benchmark
 *
 * Hierarchy:
 *   picorv32_soc
 *    ├── u_cpu (picorv32: full RV32IM + barrel shifter + 64b counters + byte wstrb)
 *    │    ├── genblk1.pcpi_mul (picorv32_pcpi_mul: 32x32 hardware multiplier)
 *    │    ├── genblk2.pcpi_div (picorv32_pcpi_div: 32/32 hardware divider)
 *    │    └── cpuregs          (32x32 2R1W regfile -> auto-extracted to emu_mem_multi)
 *    ├── u_bus    (soc_bus)    -- Address decoder & mem_valid/mem_ready handshake (SCC with u_cpu)
 *    ├── u_timer0 (soc_timer)  -- Gated-clock MMIO timer #0 (`clk_timer`)
 *    ├── u_timer1 (soc_timer)  -- Gated-clock MMIO timer #1 (`clk_timer`, multi-instantiation)
 *    ├── imem (64x32 ROM)      -- Initialized RV32IM firmware -> auto-extracted to emu_mem_multi
 *    └── dmem (64x32 SRAM)     -- Byte-write-enable (mem_wstrb) -> auto-extracted to emu_mem_multi
 *
 * Built-in RV32IM firmware:
 *   1. Computes Fibonacci F(0)..F(9) into DMEM[0..9] via SW
 *   2. Reads back via LW and accumulates sum = 88 (0x58)
 *   3. Executes hardware MUL (88*7 = 616), DIV (616/11 = 56), REM (616%11 = 0)
 *   4. Executes byte-level SB (0xAB, 0xCD) + LW readback (0x0000CDAB)
 *   5. Reads gated-clock timer0/timer1 MMIO and writes mmio_result = 0x0000D04B (53323)
 */

`include "picorv32.v"

/* ----------------------------------------------------------------------------
 * Address Decoder & Handshake Bus (forms combinational SCC with u_cpu)
 * -------------------------------------------------------------------------- */
module soc_bus (
    input  wire        mem_valid,
    input  wire [31:0] mem_addr,
    input  wire [3:0]  mem_wstrb,
    input  wire        ready_q,
    input  wire        ext_stall,
    output wire        mem_ready,
    output wire        req_fire,
    output wire        imem_re,
    output wire        dmem_re,
    output wire [3:0]  dmem_wstrb,
    output wire        timer0_re,
    output wire        timer1_re,
    output wire        mmio_res_we,
    output wire        mmio_sig_we,
    output wire        mmio_done_we
);
    assign mem_ready = ready_q & ~ext_stall;
    assign req_fire  = mem_valid & ~ready_q & ~ext_stall;

    wire is_imem  = (mem_addr[31:28] == 4'h0);
    wire is_dmem  = (mem_addr[31:28] == 4'h1);
    wire is_timer = (mem_addr[31:28] == 4'h2);
    wire is_mmio  = (mem_addr[31:28] == 4'h3);
    wire is_read  = (mem_wstrb == 4'b0000);
    wire is_write = (mem_wstrb != 4'b0000);

    assign imem_re      = req_fire && is_imem  && is_read;
    assign dmem_re      = req_fire && is_dmem  && is_read;
    assign dmem_wstrb   = (req_fire && is_dmem) ? mem_wstrb : 4'b0000;
    assign timer0_re    = req_fire && is_timer && is_read  && (mem_addr[3:0] == 4'h0);
    assign timer1_re    = req_fire && is_timer && is_read  && (mem_addr[3:0] == 4'h4);
    assign mmio_res_we  = req_fire && is_mmio  && is_write && (mem_addr[3:0] == 4'h0);
    assign mmio_sig_we  = req_fire && is_mmio  && is_write && (mem_addr[3:0] == 4'h4);
    assign mmio_done_we = req_fire && is_mmio  && is_write && (mem_addr[3:0] == 4'h8);
endmodule

/* ----------------------------------------------------------------------------
 * Gated-Clock MMIO Timer (instantiated twice: u_timer0, u_timer1)
 * -------------------------------------------------------------------------- */
module soc_timer #(
    parameter [31:0] STEP = 32'd1
) (
    input  wire        clk_gated,
    input  wire        rst_n,
    output reg  [31:0] count
);
    wire [31:0] next_count = count + STEP;

    always @(posedge clk_gated or negedge rst_n) begin
        if (!rst_n) begin
            count <= 32'h0000_0000;
        end else begin
            count <= next_count;
        end
    end
endmodule

/* ----------------------------------------------------------------------------
 * Top-Level PicoRV32 RV32IM SoC
 * -------------------------------------------------------------------------- */
module picorv32_soc (
    input  wire        clk,
    input  wire        rst_n,
    input  wire        ext_stall,
    input  wire        timer_cg_en,
    output wire        trap,
    output reg  [31:0] mmio_result,
    output reg  [31:0] mmio_sig,
    output reg         mmio_done
);
    // 1. Initialized Instruction ROM (64x32 = 2048 bits -> emu_mem_multi HAS_INIT=1)
    reg [31:0] imem [0:63];
    integer rom_i;
    initial begin
        for (rom_i = 0; rom_i < 64; rom_i = rom_i + 1)
            imem[rom_i] = 32'h00000013; // NOP

        imem[ 0] = 32'h100007B7; // 0x00: LUI  x15, 0x10000     (DMEM base)
        imem[ 1] = 32'h00000093; // 0x04: ADDI x1, x0, 0        (a = 0)
        imem[ 2] = 32'h00100113; // 0x08: ADDI x2, x0, 1        (b = 1)
        imem[ 3] = 32'h00000193; // 0x0C: ADDI x3, x0, 0        (off = 0)
        imem[ 4] = 32'h02800213; // 0x10: ADDI x4, x0, 40       (limit = 10*4)
        imem[ 5] = 32'h00378733; // 0x14: ADD  x14, x15, x3     (ptr = DMEM+off)
        imem[ 6] = 32'h00172023; // 0x18: SW   x1, 0(x14)       (dmem[i] = a)
        imem[ 7] = 32'h002082B3; // 0x1C: ADD  x5, x1, x2       (next = a + b)
        imem[ 8] = 32'h00010093; // 0x20: ADDI x1, x2, 0        (a = b)
        imem[ 9] = 32'h00028113; // 0x24: ADDI x2, x5, 0        (b = next)
        imem[10] = 32'h00418193; // 0x28: ADDI x3, x3, 4        (off += 4)
        imem[11] = 32'hFE41C4E3; // 0x2C: BLT  x3, x4, -24      (loop fib -> 0x14)
        imem[12] = 32'h00000313; // 0x30: ADDI x6, x0, 0        (sum = 0)
        imem[13] = 32'h00000193; // 0x34: ADDI x3, x0, 0        (off = 0)
        imem[14] = 32'h00378733; // 0x38: ADD  x14, x15, x3     (ptr = DMEM+off)
        imem[15] = 32'h00072383; // 0x3C: LW   x7, 0(x14)       (val = dmem[i])
        imem[16] = 32'h00730333; // 0x40: ADD  x6, x6, x7       (sum += val)
        imem[17] = 32'h00418193; // 0x44: ADDI x3, x3, 4        (off += 4)
        imem[18] = 32'hFE41C8E3; // 0x48: BLT  x3, x4, -16      (loop sum -> 0x38)
        imem[19] = 32'h00700393; // 0x4C: ADDI x7, x0, 7        (k = 7)
        imem[20] = 32'h02730433; // 0x50: MUL  x8, x6, x7       (prod = 88*7 = 616)
        imem[21] = 32'h00B00493; // 0x54: ADDI x9, x0, 11       (d = 11)
        imem[22] = 32'h02944533; // 0x58: DIV  x10, x8, x9      (quot = 616/11 = 56)
        imem[23] = 32'h029465B3; // 0x5C: REM  x11, x8, x9      (rem  = 616%11 = 0)
        imem[24] = 32'h0407A023; // 0x60: SW   x0, 64(x15)      (clear word)
        imem[25] = 32'h0AB00613; // 0x64: ADDI x12, x0, 0xAB    (byte0 = 0xAB)
        imem[26] = 32'h0CD00693; // 0x68: ADDI x13, x0, 0xCD    (byte1 = 0xCD)
        imem[27] = 32'h04C78023; // 0x6C: SB   x12, 64(x15)     (DMEM[16][7:0] = 0xAB)
        imem[28] = 32'h04D780A3; // 0x70: SB   x13, 65(x15)     (DMEM[16][15:8] = 0xCD)
        imem[29] = 32'h0407A703; // 0x74: LW   x14, 64(x15)     (packed = 0x0000CDAB)
        imem[30] = 32'h00A40833; // 0x78: ADD  x16, x8, x10     (616 + 56 = 672)
        imem[31] = 32'h00B80833; // 0x7C: ADD  x16, x16, x11    (+ rem = 672)
        imem[32] = 32'h00E80833; // 0x80: ADD  x16, x16, x14    (+ 0xCDAB = 0xD04B)
        imem[33] = 32'h200008B7; // 0x84: LUI  x17, 0x20000     (TIMER base)
        imem[34] = 32'h0008A903; // 0x88: LW   x18, 0(x17)      (t0 = timer0)
        imem[35] = 32'h0048A983; // 0x8C: LW   x19, 4(x17)      (t1 = timer1)
        imem[36] = 32'h01394A33; // 0x90: XOR  x20, x18, x19    (t_mix = t0 ^ t1)
        imem[37] = 32'h010A4A33; // 0x94: XOR  x20, x20, x16    (sig = res ^ t_mix)
        imem[38] = 32'h30000AB7; // 0x98: LUI  x21, 0x30000     (MMIO base)
        imem[39] = 32'h010AA023; // 0x9C: SW   x16, 0(x21)      (mmio_result = 0xD04B)
        imem[40] = 32'h014AA223; // 0xA0: SW   x20, 4(x21)      (mmio_sig = sig)
        imem[41] = 32'h00100B13; // 0xA4: ADDI x22, x0, 1       (done = 1)
        imem[42] = 32'h016AA423; // 0xA8: SW   x22, 8(x21)      (mmio_done = 1)
        imem[43] = 32'hF55FF06F; // 0xAC: JAL  x0, -172         (loop -> 0x00)
    end

    // 2. PicoRV32 memory interface wires
    wire        mem_valid;
    wire        mem_instr;
    wire        mem_ready;
    wire [31:0] mem_addr;
    wire [31:0] mem_wdata;
    wire [3:0]  mem_wstrb;

    wire        req_fire;
    wire        imem_re;
    wire        dmem_re;
    wire [3:0]  dmem_wstrb;
    wire        timer0_re;
    wire        timer1_re;
    wire        mmio_res_we;
    wire        mmio_sig_we;
    wire        mmio_done_we;

    reg         ready_q;
    reg  [1:0]  rd_src_q; // 0: imem, 1: dmem, 2: timer
    reg  [31:0] timer_rdata_q;

    // 3. Synchronous IMEM read
    reg [31:0] imem_rdata;
    initial imem_rdata = 32'h0000_0000;
    always @(posedge clk) begin
        if (imem_re)
            imem_rdata <= imem[mem_addr[7:2]];
    end

    // 4. Byte-Write-Enable Synchronous Data SRAM (64x32 = 2048 bits -> emu_mem_multi)
    reg [31:0] dmem [0:63];
    reg [31:0] dmem_rdata;
    initial dmem_rdata = 32'h0000_0000;
    always @(posedge clk) begin
        if (dmem_wstrb[0]) dmem[mem_addr[7:2]][ 7: 0] <= mem_wdata[ 7: 0];
        if (dmem_wstrb[1]) dmem[mem_addr[7:2]][15: 8] <= mem_wdata[15: 8];
        if (dmem_wstrb[2]) dmem[mem_addr[7:2]][23:16] <= mem_wdata[23:16];
        if (dmem_wstrb[3]) dmem[mem_addr[7:2]][31:24] <= mem_wdata[31:24];
        if (dmem_re)
            dmem_rdata <= dmem[mem_addr[7:2]];
    end

    // 5. Glitch-free ICG gated clock domain for dual MMIO timers
    reg timer_cg_q;
    always @(negedge clk or negedge rst_n) begin
        if (!rst_n)
            timer_cg_q <= 1'b0;
        else
            timer_cg_q <= timer_cg_en;
    end
    wire clk_timer = clk & timer_cg_q;

    wire [31:0] timer0_cnt;
    wire [31:0] timer1_cnt;

    soc_timer #(.STEP(32'd1)) u_timer0 (
        .clk_gated (clk_timer),
        .rst_n     (rst_n),
        .count     (timer0_cnt)
    );

    soc_timer #(.STEP(32'd3)) u_timer1 (
        .clk_gated (clk_timer),
        .rst_n     (rst_n),
        .count     (timer1_cnt)
    );

    // 6. Bus response & read data mux
    always @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            ready_q       <= 1'b0;
            rd_src_q      <= 2'd0;
            timer_rdata_q <= 32'h0000_0000;
        end else begin
            if (mem_ready)
                ready_q <= 1'b0;
            else if (req_fire)
                ready_q <= 1'b1;

            if (imem_re)
                rd_src_q <= 2'd0;
            else if (dmem_re)
                rd_src_q <= 2'd1;
            else if (timer0_re) begin
                rd_src_q      <= 2'd2;
                timer_rdata_q <= timer0_cnt;
            end else if (timer1_re) begin
                rd_src_q      <= 2'd2;
                timer_rdata_q <= timer1_cnt;
            end
        end
    end

    wire [31:0] mem_rdata = (rd_src_q == 2'd0) ? imem_rdata :
                            (rd_src_q == 2'd1) ? dmem_rdata : timer_rdata_q;

    // 7. Full RV32IM PicoRV32 Core
    picorv32 #(
        .ENABLE_COUNTERS      (1),
        .ENABLE_COUNTERS64    (0),
        .ENABLE_REGS_16_31    (1),
        .ENABLE_REGS_DUALPORT (1),
        .TWO_STAGE_SHIFT      (1),
        .BARREL_SHIFTER       (1),
        .COMPRESSED_ISA       (0),
        .CATCH_MISALIGN       (0),
        .CATCH_ILLINSN        (0),
        .ENABLE_PCPI          (0),
        .ENABLE_MUL           (1),
        .ENABLE_FAST_MUL      (0),
        .ENABLE_DIV           (1),
        .ENABLE_IRQ           (0),
        .REGS_INIT_ZERO       (1),
        .PROGADDR_RESET       (32'h0000_0000)
    ) u_cpu (
        .clk        (clk),
        .resetn     (rst_n),
        .trap       (trap),
        .mem_valid  (mem_valid),
        .mem_instr  (mem_instr),
        .mem_ready  (mem_ready),
        .mem_addr   (mem_addr),
        .mem_wdata  (mem_wdata),
        .mem_wstrb  (mem_wstrb),
        .mem_rdata  (mem_rdata),
        .mem_la_read  (),
        .mem_la_write (),
        .mem_la_addr  (),
        .mem_la_wdata (),
        .mem_la_wstrb (),
        .pcpi_valid (),
        .pcpi_insn  (),
        .pcpi_rs1   (),
        .pcpi_rs2   (),
        .pcpi_wr    (1'b0),
        .pcpi_rd    (32'h0),
        .pcpi_wait  (1'b0),
        .pcpi_ready (1'b0),
        .irq        (32'h0),
        .eoi        ()
    );

    soc_bus u_bus (
        .mem_valid    (mem_valid),
        .mem_addr     (mem_addr),
        .mem_wstrb    (mem_wstrb),
        .ready_q      (ready_q),
        .ext_stall    (ext_stall),
        .mem_ready    (mem_ready),
        .req_fire     (req_fire),
        .imem_re      (imem_re),
        .dmem_re      (dmem_re),
        .dmem_wstrb   (dmem_wstrb),
        .timer0_re    (timer0_re),
        .timer1_re    (timer1_re),
        .mmio_res_we  (mmio_res_we),
        .mmio_sig_we  (mmio_sig_we),
        .mmio_done_we (mmio_done_we)
    );

    // 8. MMIO output registers
    always @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            mmio_result <= 32'h0000_0000;
            mmio_sig    <= 32'h0000_0000;
            mmio_done   <= 1'b0;
        end else begin
            if (mmio_res_we)  mmio_result <= mem_wdata;
            if (mmio_sig_we)  mmio_sig    <= mem_wdata;
            if (mmio_done_we) mmio_done   <= mem_wdata[0];
        end
    end
endmodule
