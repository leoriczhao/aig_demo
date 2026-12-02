/* Behavioral model of hard IP macro (DSP MAC unit), linked only for RTL/emu simulation */
module dsp_mac_ip (
    input  wire        clk,
    input  wire        rst_n,
    input  wire        en,
    input  wire [15:0] a,
    input  wire [15:0] b,
    output reg  [31:0] mac_out
);
    always @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            mac_out <= 32'h0000_0000;
        end else if (en) begin
            mac_out <= mac_out + (a * b);
        end
    end
endmodule
