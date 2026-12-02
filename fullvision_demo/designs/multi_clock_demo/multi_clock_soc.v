/* fullvision_demo: Multi-clock, dual-edge, gated-clock, and derived-clock test DUT
 *
 * Exercises:
 *   1. clk_fast (posedge domain) + negedge clk_fast (dual-edge domain)
 *   2. clk_slow (non-commensurate independent clock domain, e.g. 10ns vs 17ns)
 *   3. gclk     (glitch-free synchronous gated clock: clk_fast & cg_en_reg)
 *   4. div_clk  (register-divided derived clock: clk_fast / 2)
 */

module multi_clock_soc (
    input  wire       clk_fast,
    input  wire       clk_slow,
    input  wire       rst_n,
    input  wire       cg_en,
    input  wire [7:0] din,
    output reg  [7:0] fast_cnt,
    output reg  [7:0] neg_capture,
    output reg  [7:0] gated_cnt,
    output reg  [7:0] div_cnt,
    output reg  [7:0] slow_acc,
    output wire [7:0] status_mix
);
    // 1. Posedge clk_fast domain
    wire [7:0] fast_next = fast_cnt + din;
    always @(posedge clk_fast or negedge rst_n) begin
        if (!rst_n) begin
            fast_cnt <= 8'h01;
        end else begin
            fast_cnt <= fast_next;
        end
    end

    // 2. Negedge clk_fast domain (dual-edge)
    wire [7:0] neg_comb = fast_cnt ^ din;
    always @(negedge clk_fast or negedge rst_n) begin
        if (!rst_n) begin
            neg_capture <= 8'h00;
        end else begin
            neg_capture <= neg_comb;
        end
    end

    // 3. Glitch-free gated clock (cg_en latched on negedge clk_fast; forced high during reset)
    reg cg_en_reg;
    always @(negedge clk_fast or negedge rst_n) begin
        if (!rst_n) begin
            cg_en_reg <= 1'b1;
        end else begin
            cg_en_reg <= cg_en;
        end
    end

    wire gclk = clk_fast & cg_en_reg;

    always @(posedge gclk or negedge rst_n) begin
        if (!rst_n) begin
            gated_cnt <= 8'h10;
        end else begin
            gated_cnt <= gated_cnt + 8'h03;
        end
    end

    // 4. Register-divided derived clock (clk_fast / 2)
    reg div_clk;
    always @(posedge clk_fast or negedge rst_n) begin
        if (!rst_n) begin
            div_clk <= 1'b0;
        end else begin
            div_clk <= ~div_clk;
        end
    end

    always @(posedge div_clk or negedge rst_n) begin
        if (!rst_n) begin
            div_cnt <= 8'h20;
        end else begin
            div_cnt <= div_cnt + 8'h05;
        end
    end

    // 5. Independent clk_slow domain (non-integer frequency ratio)
    wire [7:0] slow_comb = slow_acc + (fast_cnt ^ gated_cnt);
    always @(posedge clk_slow or negedge rst_n) begin
        if (!rst_n) begin
            slow_acc <= 8'h00;
        end else begin
            slow_acc <= slow_comb;
        end
    end

    assign status_mix = (fast_cnt ^ neg_capture) + (gated_cnt ^ div_cnt) + slow_acc;
endmodule
