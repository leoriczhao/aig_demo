/* fullvision_demo: Multi-FPGA Scheme B Comprehensive Stress Test DUT
 *
 * Simultaneously exercises ALL key multi-FPGA challenges (M1 + M2 + M3):
 *   1. Multi-instantiated identical module (`stress_core` instantiated as u_core0 & u_core1)
 *      -> verifies per-instance `<hier_path>.aag` no-overwrite
 *   2. 32-bit register split across 2 FPGAs (`u_core0.pc[15:0]` on FPGA0, `pc[31:16]` on FPGA1)
 *      -> verifies `reg_placement_map` bit-level aggregation & zero-stitch VCD
 *   3. Single-cycle 2-hop combinational round-trip `FPGA0 -> FPGA1 -> FPGA0`:
 *      `u_hop0 (FPGA0) -> cut_01 -> u_hop1 (FPGA1) -> cut_10 -> u_hop2 (FPGA0) -> reg_b (FPGA0)`
 *      -> verifies both `post_settle` and `pre_edge` (-1 tick) timing alignment
 *   4. Cross-FPGA gated clock (`clk_gated` generated on FPGA0 -> clocks `gated_cnt` on FPGA1)
 *      -> verifies both `is_clock_cut` Phase-1 fallback and `-replicate_clocks`
 *   5. Bidirectional combinational sibling handshake (`u_req <-> top <-> u_arb`)
 *      -> forms 3-module cyclic SCC `{multi_fpga_stress, u_req, u_arb}`, verifying
 *         Stage 2 Tarjan SCC + Fixed-Point Iteration convergence
 *   6. Auto-extracted sync Memory blackbox (`sram` 64x8 = 512 bits on FPGA1 -> feeds FPGA0)
 */

module stress_core #(
    parameter [7:0] TAG = 8'h11
) (
    input  wire        clk,
    input  wire        rst_n,
    input  wire        en,
    input  wire [7:0]  din,
    output reg  [31:0] pc,
    output wire [7:0]  mix_out
);
    wire [31:0] step_val = {24'h000001, din ^ TAG};
    wire [31:0] next_pc  = pc + step_val;

    assign mix_out = pc[7:0] ^ pc[15:8] ^ pc[23:16] ^ pc[31:24];

    always @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            pc <= {TAG, 8'h22, 8'h33, TAG ^ 8'h55};
        end else if (en) begin
            pc <= next_pc;
        end
    end
endmodule

/* Pure combinational hop stages for explicit FPGA0 -> FPGA1 -> FPGA0 2-hop path */
module hop_stage0 (
    input  wire [7:0] a,
    input  wire [7:0] b,
    output wire [7:0] y
);
    wire [7:0] x = a ^ b;
    assign y = x + 8'h0D;
endmodule

module hop_stage1 (
    input  wire [7:0] in_from_f0,
    input  wire [7:0] high_pc,
    output wire [7:0] y
);
    wire [7:0] t = in_from_f0 + 8'h3C;
    assign y = t ^ high_pc;
endmodule

module hop_stage2 (
    input  wire [7:0] in_from_f1,
    input  wire [7:0] ack_val,
    output wire [7:0] y
);
    assign y = (in_from_f1 + ack_val) ^ 8'hA5;
endmodule

/* Bidirectional combinational sibling pair: u_req <-> top <-> u_arb */
module req_unit (
    input  wire       req_en,
    input  wire [7:0] pc_low,
    input  wire       gnt_in,
    output wire       req_out,
    output wire [7:0] ack_val
);
    // req_out does NOT depend on gnt_in (acyclic at pin level, cyclic at module level!)
    assign req_out = req_en & (pc_low[0] | pc_low[1]);
    // ack_val DOES depend on gnt_in coming back from sibling u_arb through top
    wire [7:0] masked = pc_low ^ 8'h5A;
    assign ack_val = gnt_in ? masked : (pc_low & 8'h0F);
endmodule

module arb_unit (
    input  wire       req_in,
    input  wire       arb_mask,
    output wire       gnt_out,
    output wire [1:0] arb_status
);
    assign gnt_out    = req_in & arb_mask;
    assign arb_status = {req_in, gnt_out};
endmodule

module multi_fpga_stress (
    input  wire       clk,
    input  wire       rst_n,
    input  wire       en,
    input  wire       cg_en,
    input  wire       arb_mask,
    input  wire [7:0] din,
    input  wire       mem_we,
    input  wire       mem_re,
    input  wire [5:0] mem_addr,
    output reg  [7:0] reg_b,
    output reg  [7:0] gated_cnt,
    output reg  [7:0] mem_sum,
    output wire [7:0] top_summary
);
    // 1. Two identical instances of stress_core (verifies no .aag overwrite!)
    wire [31:0] c0_pc;
    wire [7:0]  c0_mix;
    stress_core #(.TAG(8'h11)) u_core0 (
        .clk     (clk),
        .rst_n   (rst_n),
        .en      (en),
        .din     (din),
        .pc      (c0_pc),
        .mix_out (c0_mix)
    );

    wire [31:0] c1_pc;
    wire [7:0]  c1_mix;
    stress_core #(.TAG(8'h11)) u_core1 (
        .clk     (clk),
        .rst_n   (rst_n),
        .en      (en),
        .din     (c0_mix),
        .pc      (c1_pc),
        .mix_out (c1_mix)
    );

    // 2. Bidirectional sibling combinational handshake: u_req <-> top <-> u_arb
    wire       req_sig;
    wire       gnt_sig;
    wire [7:0] ack_val;
    wire [1:0] arb_status;

    req_unit u_req (
        .req_en  (en),
        .pc_low  (c0_pc[7:0]),
        .gnt_in  (gnt_sig),
        .req_out (req_sig),
        .ack_val (ack_val)
    );

    arb_unit u_arb (
        .req_in     (req_sig),
        .arb_mask   (arb_mask),
        .gnt_out    (gnt_sig),
        .arb_status (arb_status)
    );

    // 3. Single-cycle 2-hop combinational path: FPGA0 -> FPGA1 -> FPGA0 -> reg_b (FPGA0)
    wire [7:0] hop_s0;
    wire [7:0] hop_s1;
    wire [7:0] hop_s2;

    hop_stage0 u_hop0 (
        .a (c0_pc[7:0]),
        .b (din),
        .y (hop_s0)
    );

    hop_stage1 u_hop1 (
        .in_from_f0 (hop_s0),
        .high_pc    (c0_pc[23:16]),
        .y          (hop_s1)
    );

    hop_stage2 u_hop2 (
        .in_from_f1 (hop_s1),
        .ack_val    (ack_val),
        .y          (hop_s2)
    );

    always @(posedge clk or negedge rst_n) begin
        if (!rst_n)
            reg_b <= 8'h00;
        else
            reg_b <= hop_s2;
    end

    // 4. Cross-FPGA gated clock: cg_latched & clk_gated on FPGA0 -> gated_cnt on FPGA1
    reg cg_en_q;
    always @(negedge clk or negedge rst_n) begin
        if (!rst_n)
            cg_en_q <= 1'b0;
        else
            cg_en_q <= cg_en;
    end

    wire clk_gated = clk & cg_en_q;

    always @(posedge clk_gated or negedge rst_n) begin
        if (!rst_n)
            gated_cnt <= 8'h00;
        else
            gated_cnt <= gated_cnt + hop_s0 + 8'h01;
    end

    // 5. Synchronous 64x8 SRAM (512 bits -> auto-extracted to emu_mem_sync on FPGA1)
    reg [7:0] sram [0:63];
    reg [7:0] mem_rdata;
    always @(posedge clk) begin
        if (mem_we)
            sram[mem_addr] <= hop_s1;
        if (mem_re)
            mem_rdata <= sram[mem_addr];
    end

    // mem_sum lives on FPGA0, consuming mem_rdata from FPGA1 blackbox!
    reg mem_re_d1;
    always @(posedge clk or negedge rst_n) begin
        if (!rst_n)
            mem_re_d1 <= 1'b0;
        else
            mem_re_d1 <= mem_re;
    end

    always @(posedge clk or negedge rst_n) begin
        if (!rst_n)
            mem_sum <= 8'h00;
        else if (mem_re_d1)
            mem_sum <= mem_sum ^ mem_rdata;
    end

    assign top_summary = reg_b ^ gated_cnt ^ mem_sum ^ c1_mix ^ {6'b0, arb_status};
endmodule
