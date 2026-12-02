/* fullvision_demo: Multi-level hierarchical dual-core test DUT
 *
 * Hierarchy:
 *   hier_dual_core
 *     ├── u_core0 (core_slice)
 *     │     └── u_alu (alu_unit)
 *     └── u_core1 (core_slice)
 *           └── u_alu (alu_unit)
 *
 * Verifies:
 *   - Multi-level RTL signal preservation across Yosys flatten
 *   - Duplicate submodule instances with identical local signal names
 *   - Nested VCD $scope/$upscope emission & Golden RTL comparison
 */

module alu_unit (
    input  wire [7:0] a,
    input  wire [7:0] b,
    input  wire [1:0] op,
    output wire [7:0] res
);
    wire [7:0] sum  = a + b;
    wire [7:0] diff = a - b;
    wire [7:0] xval = a ^ b;
    wire [7:0] aval = a & b;

    assign res = (op == 2'b00) ? sum :
                 (op == 2'b01) ? diff :
                 (op == 2'b10) ? xval : aval;
endmodule

module core_slice #(
    parameter [7:0] CORE_ID = 8'h00
) (
    input  wire       clk,
    input  wire       rst_n,
    input  wire       en,
    input  wire [1:0] op,
    input  wire [7:0] din,
    output reg  [7:0] pc,
    output reg  [7:0] acc,
    output wire [7:0] alu_out
);
    wire [7:0] operand_b = din ^ CORE_ID;

    alu_unit u_alu (
        .a   (acc),
        .b   (operand_b),
        .op  (op),
        .res (alu_out)
    );

    wire [7:0] next_acc = alu_out + pc;

    always @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            pc  <= CORE_ID;
            acc <= 8'h01;
        end else if (en) begin
            pc  <= pc + 8'h01;
            acc <= next_acc;
        end
    end
endmodule

module hier_dual_core (
    input  wire       clk,
    input  wire       rst_n,
    input  wire       en,
    input  wire [1:0] op,
    input  wire [7:0] din,
    output wire [7:0] core0_acc,
    output wire [7:0] core1_acc,
    output wire [7:0] combined_out
);
    wire [7:0] core0_pc;
    wire [7:0] core1_pc;
    wire [7:0] core0_alu;
    wire [7:0] core1_alu;

    core_slice #(.CORE_ID(8'h10)) u_core0 (
        .clk     (clk),
        .rst_n   (rst_n),
        .en      (en),
        .op      (op),
        .din     (din),
        .pc      (core0_pc),
        .acc     (core0_acc),
        .alu_out (core0_alu)
    );

    core_slice #(.CORE_ID(8'hA5)) u_core1 (
        .clk     (clk),
        .rst_n   (rst_n),
        .en      (en),
        .op      (op ^ 2'b01),
        .din     (core0_alu),
        .pc      (core1_pc),
        .acc     (core1_acc),
        .alu_out (core1_alu)
    );

    assign combined_out = (core0_acc ^ core1_acc) + (core0_pc ^ core1_pc);
endmodule
