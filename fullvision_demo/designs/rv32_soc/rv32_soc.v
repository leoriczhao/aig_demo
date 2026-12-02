/* fullvision_demo: Compact Modular RV32I-Subset SoC Benchmark
 *
 * Hierarchy:
 *   rv32_soc
 *    ├── u_cpu (rv32_cpu)
 *    │    ├── u_decode  (rv32_decode)   -- RV32I instruction decode & imm gen
 *    │    ├── u_regfile (rv32_regfile)  -- 16x32 register file (x0=0, x1..x15 DFFs)
 *    │    └── u_alu     (rv32_alu)      -- 32-bit ALU & branch comparator
 *    ├── u_bus    (rv32_bus)            -- Address decoder & combinational req/gnt handshake
 *    ├── u_timer0 (rv32_timer)          -- MMIO timer #0 on gated clock domain `clk_timer`
 *    ├── u_timer1 (rv32_timer)          -- MMIO timer #1 on gated clock domain `clk_timer`
 *    ├── imem (32x32 initialized ROM)   -- Auto-extracted to emu_mem_multi (HAS_INIT=1)
 *    └── dmem (32x32 sync SRAM)         -- Auto-extracted to emu_mem_sync
 *
 * Built-in RV32I firmware:
 *   Computes Fibonacci F(0)..F(9) into DMEM[0..9], reads all 10 words back via LW,
 *   accumulates sum = 88 (0x58), mixes with gated-clock timer0/timer1 MMIO reads,
 *   writes mmio_sum (0x200) & mmio_sig (0x204), and loops.
 */

/* ----------------------------------------------------------------------------
 * RV32I Instruction Decoder
 * -------------------------------------------------------------------------- */
module rv32_decode (
    input  wire [31:0] instr,
    output wire [3:0]  rs1,
    output wire [3:0]  rs2,
    output wire [3:0]  rd,
    output wire [2:0]  funct3,
    output wire        funct7_5,
    output wire [31:0] imm,
    output wire        is_alu_reg,
    output wire        is_alu_imm,
    output wire        is_load,
    output wire        is_store,
    output wire        is_branch,
    output wire        is_jal,
    output wire        is_lui
);
    wire [6:0] opcode = instr[6:0];

    assign rs1      = instr[18:15];
    assign rs2      = instr[23:20];
    assign rd       = instr[10:7];
    assign funct3   = instr[14:12];
    assign funct7_5 = instr[30];

    assign is_alu_reg = (opcode == 7'b0110011);
    assign is_alu_imm = (opcode == 7'b0010011);
    assign is_load    = (opcode == 7'b0000011);
    assign is_store   = (opcode == 7'b0100011);
    assign is_branch  = (opcode == 7'b1100011);
    assign is_jal     = (opcode == 7'b1101111);
    assign is_lui     = (opcode == 7'b0110111);

    wire [31:0] imm_i = {{20{instr[31]}}, instr[31:20]};
    wire [31:0] imm_s = {{20{instr[31]}}, instr[31:25], instr[11:7]};
    wire [31:0] imm_b = {{19{instr[31]}}, instr[31], instr[7], instr[30:25], instr[11:8], 1'b0};
    wire [31:0] imm_u = {instr[31:12], 12'b0};
    wire [31:0] imm_j = {{11{instr[31]}}, instr[31], instr[19:12], instr[20], instr[30:21], 1'b0};

    assign imm = is_store  ? imm_s :
                 is_branch ? imm_b :
                 is_lui    ? imm_u :
                 is_jal    ? imm_j : imm_i;
endmodule

/* ----------------------------------------------------------------------------
 * RV32 32-bit ALU & Branch Comparator
 * -------------------------------------------------------------------------- */
module rv32_alu (
    input  wire [31:0] op_a,
    input  wire [31:0] op_b,
    input  wire [2:0]  funct3,
    input  wire        sub_flag,
    output wire [31:0] result,
    output wire        br_taken
);
    wire [31:0] sum_val = sub_flag ? (op_a - op_b) : (op_a + op_b);
    wire [31:0] xor_val = op_a ^ op_b;
    wire [31:0] or_val  = op_a | op_b;
    wire [31:0] and_val = op_a & op_b;
    wire [31:0] sll_val = op_a << op_b[4:0];
    wire [31:0] srl_val = op_a >> op_b[4:0];
    wire        lt_signed = ($signed(op_a) < $signed(op_b));

    assign result = (funct3 == 3'b000) ? sum_val :
                    (funct3 == 3'b100) ? xor_val :
                    (funct3 == 3'b110) ? or_val  :
                    (funct3 == 3'b111) ? and_val :
                    (funct3 == 3'b001) ? sll_val :
                    (funct3 == 3'b101) ? srl_val :
                    (funct3 == 3'b010) ? {31'b0, lt_signed} : sum_val;

    wire eq_val = (op_a == op_b);
    assign br_taken = (funct3 == 3'b000) ? eq_val :
                      (funct3 == 3'b001) ? ~eq_val :
                      (funct3 == 3'b100) ? lt_signed : 1'b0;
endmodule

/* ----------------------------------------------------------------------------
 * RV32E/I 16x32 Register File (x0 hardwired 0, x1..x15 resettable DFFs)
 * -------------------------------------------------------------------------- */
module rv32_regfile (
    input  wire        clk,
    input  wire        rst_n,
    input  wire [3:0]  rs1_addr,
    input  wire [3:0]  rs2_addr,
    input  wire        we,
    input  wire [3:0]  rd_addr,
    input  wire [31:0] rd_data,
    output wire [31:0] rs1_data,
    output wire [31:0] rs2_data
);
    reg [31:0] regs [1:15];
    integer i;

    always @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            for (i = 1; i < 16; i = i + 1) begin
                regs[i] <= 32'h0000_0000;
            end
        end else if (we && rd_addr != 4'd0) begin
            regs[rd_addr] <= rd_data;
        end
    end

    assign rs1_data = (rs1_addr == 4'd0) ? 32'h0000_0000 : regs[rs1_addr];
    assign rs2_data = (rs2_addr == 4'd0) ? 32'h0000_0000 : regs[rs2_addr];
endmodule

/* ----------------------------------------------------------------------------
 * RV32 CPU Core (2-state execution with 1-cycle synchronous load)
 * -------------------------------------------------------------------------- */
module rv32_cpu (
    input  wire        clk,
    input  wire        rst_n,
    input  wire [31:0] imem_rdata,
    input  wire        bus_gnt,
    input  wire [31:0] bus_rdata,
    output reg  [31:0] pc,
    output wire        bus_req,
    output wire        bus_we,
    output wire        bus_re,
    output wire [31:0] bus_addr,
    output wire [31:0] bus_wdata
);
    reg load_wait;

    wire [3:0]  rs1, rs2, rd;
    wire [2:0]  funct3;
    wire        funct7_5;
    wire [31:0] imm;
    wire        is_alu_reg, is_alu_imm, is_load, is_store, is_branch, is_jal, is_lui;

    rv32_decode u_decode (
        .instr      (imem_rdata),
        .rs1        (rs1),
        .rs2        (rs2),
        .rd         (rd),
        .funct3     (funct3),
        .funct7_5   (funct7_5),
        .imm        (imm),
        .is_alu_reg (is_alu_reg),
        .is_alu_imm (is_alu_imm),
        .is_load    (is_load),
        .is_store   (is_store),
        .is_branch  (is_branch),
        .is_jal     (is_jal),
        .is_lui     (is_lui)
    );

    wire [31:0] rs1_data;
    wire [31:0] rs2_data;

    wire [31:0] alu_op_b   = (is_alu_reg || is_branch) ? rs2_data : imm;
    wire [2:0]  alu_funct3 = (is_load || is_store) ? 3'b000 : funct3;
    wire        alu_sub    = is_alu_reg && funct7_5 && (funct3 == 3'b000);
    wire [31:0] alu_res;
    wire        br_taken;

    rv32_alu u_alu (
        .op_a     (rs1_data),
        .op_b     (alu_op_b),
        .funct3   (alu_funct3),
        .sub_flag (alu_sub),
        .result   (alu_res),
        .br_taken (br_taken)
    );

    // Bus request does NOT depend on bus_gnt (acyclic at pin level; cyclic with u_bus at module level!)
    assign bus_req   = (is_load || is_store) && !load_wait;
    assign bus_we    = is_store && !load_wait;
    assign bus_re    = is_load  && !load_wait;
    assign bus_addr  = alu_res;
    assign bus_wdata = rs2_data;

    wire [31:0] pc_plus_4  = pc + 32'd4;
    wire [31:0] pc_target  = pc + imm;
    wire        take_jump  = is_jal || (is_branch && br_taken);
    wire        exec_done  = load_wait || (!bus_req) || (is_store && bus_gnt);
    wire [31:0] next_pc    = take_jump ? pc_target : pc_plus_4;

    wire        rf_we   = load_wait || is_alu_reg || is_alu_imm || is_jal || is_lui;
    wire [31:0] rf_wdata = load_wait ? bus_rdata :
                           is_jal    ? pc_plus_4 :
                           is_lui    ? imm       : alu_res;

    rv32_regfile u_regfile (
        .clk      (clk),
        .rst_n    (rst_n),
        .rs1_addr (rs1),
        .rs2_addr (rs2),
        .we       (rf_we),
        .rd_addr  (rd),
        .rd_data  (rf_wdata),
        .rs1_data (rs1_data),
        .rs2_data (rs2_data)
    );

    always @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            pc        <= 32'h0000_0000;
            load_wait <= 1'b0;
        end else if (load_wait) begin
            pc        <= pc_plus_4;
            load_wait <= 1'b0;
        end else if (is_load && bus_gnt) begin
            load_wait <= 1'b1;
        end else if (exec_done) begin
            pc        <= next_pc;
        end
    end
endmodule

/* ----------------------------------------------------------------------------
 * Address Decoder & Combinational Handshake Bus
 * -------------------------------------------------------------------------- */
module rv32_bus (
    input  wire        bus_req,
    input  wire        bus_we,
    input  wire        bus_re,
    input  wire [31:0] bus_addr,
    input  wire        ext_stall,
    output wire        bus_gnt,
    output wire        dmem_we,
    output wire        dmem_re,
    output wire        timer0_sel,
    output wire        timer1_sel,
    output wire        mmio_sum_we,
    output wire        mmio_sig_we
);
    assign bus_gnt = bus_req & ~ext_stall;

    wire is_dmem   = (bus_addr[11:8] == 4'h0);
    wire is_timer  = (bus_addr[11:8] == 4'h1);
    wire is_mmio   = (bus_addr[11:8] == 4'h2);

    assign dmem_we     = bus_gnt && bus_we && is_dmem;
    assign dmem_re     = bus_gnt && bus_re && is_dmem;
    assign timer0_sel  = bus_gnt && bus_re && is_timer && (bus_addr[3:0] == 4'h0);
    assign timer1_sel  = bus_gnt && bus_re && is_timer && (bus_addr[3:0] == 4'h4);
    assign mmio_sum_we = bus_gnt && bus_we && is_mmio  && (bus_addr[3:0] == 4'h0);
    assign mmio_sig_we = bus_gnt && bus_we && is_mmio  && (bus_addr[3:0] == 4'h4);
endmodule

/* ----------------------------------------------------------------------------
 * Gated-Clock MMIO Timer Peripheral (instantiated twice: u_timer0, u_timer1)
 * -------------------------------------------------------------------------- */
module rv32_timer #(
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
 * Top-Level RV32I SoC
 * -------------------------------------------------------------------------- */
module rv32_soc (
    input  wire        clk,
    input  wire        rst_n,
    input  wire        ext_stall,
    input  wire        timer_cg_en,
    output wire [31:0] pc_out,
    output reg  [31:0] mmio_sum,
    output reg  [31:0] mmio_sig
);
    // 1. Initialized Instruction ROM (32x32 = 1024 bits -> auto-extracted to emu_mem_multi)
    reg [31:0] imem [0:31];
    initial begin
        imem[ 0] = 32'h00000093; // 0x00: ADDI x1, x0, 0      (a = 0)
        imem[ 1] = 32'h00100113; // 0x04: ADDI x2, x0, 1      (b = 1)
        imem[ 2] = 32'h00000193; // 0x08: ADDI x3, x0, 0      (addr = 0)
        imem[ 3] = 32'h02800213; // 0x0C: ADDI x4, x0, 40     (limit = 10*4)
        imem[ 4] = 32'h0011A023; // 0x10: SW   x1, 0(x3)      (dmem[i] = a)
        imem[ 5] = 32'h002082B3; // 0x14: ADD  x5, x1, x2     (next = a + b)
        imem[ 6] = 32'h00010093; // 0x18: ADDI x1, x2, 0      (a = b)
        imem[ 7] = 32'h00028113; // 0x1C: ADDI x2, x5, 0      (b = next)
        imem[ 8] = 32'h00418193; // 0x20: ADDI x3, x3, 4      (addr += 4)
        imem[ 9] = 32'hFE41C6E3; // 0x24: BLT  x3, x4, -20    (loop fib)
        imem[10] = 32'h00000313; // 0x28: ADDI x6, x0, 0      (sum = 0)
        imem[11] = 32'h00000193; // 0x2C: ADDI x3, x0, 0      (addr = 0)
        imem[12] = 32'h0001A383; // 0x30: LW   x7, 0(x3)      (val = dmem[i])
        imem[13] = 32'h00730333; // 0x34: ADD  x6, x6, x7     (sum += val)
        imem[14] = 32'h00418193; // 0x38: ADDI x3, x3, 4      (addr += 4)
        imem[15] = 32'hFE41CAE3; // 0x3C: BLT  x3, x4, -12    (loop sum)
        imem[16] = 32'h10000413; // 0x40: ADDI x8, x0, 0x100  (timer base)
        imem[17] = 32'h00042483; // 0x44: LW   x9, 0(x8)      (t0 = timer0)
        imem[18] = 32'h00442503; // 0x48: LW   x10, 4(x8)     (t1 = timer1)
        imem[19] = 32'h00A4C5B3; // 0x4C: XOR  x11, x9, x10   (t_mix = t0 ^ t1)
        imem[20] = 32'h00B30633; // 0x50: ADD  x12, x6, x11   (sig = sum + t_mix)
        imem[21] = 32'h20000693; // 0x54: ADDI x13, x0, 0x200 (mmio base)
        imem[22] = 32'h0066A023; // 0x58: SW   x6, 0(x13)     (mmio_sum = 88)
        imem[23] = 32'h00C6A223; // 0x5C: SW   x12, 4(x13)    (mmio_sig = sig)
        imem[24] = 32'hFA1FF06F; // 0x60: JAL  x0, -96        (restart)
        imem[25] = 32'h00000013;
        imem[26] = 32'h00000013;
        imem[27] = 32'h00000013;
        imem[28] = 32'h00000013;
        imem[29] = 32'h00000013;
        imem[30] = 32'h00000013;
        imem[31] = 32'h00000013;
    end

    wire [31:0] cpu_pc;
    wire [31:0] imem_rdata = imem[cpu_pc[6:2]];
    assign pc_out = cpu_pc;

    // 2. CPU <-> Bus bidirectional handshake wires
    wire        bus_req;
    wire        bus_we;
    wire        bus_re;
    wire [31:0] bus_addr;
    wire [31:0] bus_wdata;
    wire        bus_gnt;
    wire        dmem_we;
    wire        dmem_re;
    wire        timer0_sel;
    wire        timer1_sel;
    wire        mmio_sum_we;
    wire        mmio_sig_we;

    // 3. Synchronous Data SRAM (32x32 = 1024 bits -> auto-extracted to emu_mem_sync)
    reg [31:0] dmem [0:31];
    reg [31:0] dmem_rdata;
    initial dmem_rdata = 32'h0000_0000;
    always @(posedge clk) begin
        if (dmem_we)
            dmem[bus_addr[6:2]] <= bus_wdata;
        if (dmem_re)
            dmem_rdata <= dmem[bus_addr[6:2]];
    end

    // 4. Glitch-free ICG gated clock domain for dual MMIO timers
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

    rv32_timer #(.STEP(32'd1)) u_timer0 (
        .clk_gated (clk_timer),
        .rst_n     (rst_n),
        .count     (timer0_cnt)
    );

    rv32_timer #(.STEP(32'd3)) u_timer1 (
        .clk_gated (clk_timer),
        .rst_n     (rst_n),
        .count     (timer1_cnt)
    );

    // 1-cycle registered read mux (matches synchronous SRAM read latency)
    reg [1:0]  rd_src_q; // 0: dmem, 1: timer0, 2: timer1
    reg [31:0] timer_rdata_q;
    always @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            rd_src_q      <= 2'd0;
            timer_rdata_q <= 32'h0000_0000;
        end else if (dmem_re) begin
            rd_src_q      <= 2'd0;
        end else if (timer0_sel) begin
            rd_src_q      <= 2'd1;
            timer_rdata_q <= timer0_cnt;
        end else if (timer1_sel) begin
            rd_src_q      <= 2'd2;
            timer_rdata_q <= timer1_cnt;
        end
    end

    wire [31:0] bus_rdata = (rd_src_q == 2'd0) ? dmem_rdata : timer_rdata_q;

    rv32_cpu u_cpu (
        .clk        (clk),
        .rst_n      (rst_n),
        .imem_rdata (imem_rdata),
        .bus_gnt    (bus_gnt),
        .bus_rdata  (bus_rdata),
        .pc         (cpu_pc),
        .bus_req    (bus_req),
        .bus_we     (bus_we),
        .bus_re     (bus_re),
        .bus_addr   (bus_addr),
        .bus_wdata  (bus_wdata)
    );

    rv32_bus u_bus (
        .bus_req     (bus_req),
        .bus_we      (bus_we),
        .bus_re      (bus_re),
        .bus_addr    (bus_addr),
        .ext_stall   (ext_stall),
        .bus_gnt     (bus_gnt),
        .dmem_we     (dmem_we),
        .dmem_re     (dmem_re),
        .timer0_sel  (timer0_sel),
        .timer1_sel  (timer1_sel),
        .mmio_sum_we (mmio_sum_we),
        .mmio_sig_we (mmio_sig_we)
    );

    // MMIO output registers
    always @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            mmio_sum <= 32'h0000_0000;
            mmio_sig <= 32'h0000_0000;
        end else begin
            if (mmio_sum_we)
                mmio_sum <= bus_wdata;
            if (mmio_sig_we)
                mmio_sig <= bus_wdata;
        end
    end
endmodule
