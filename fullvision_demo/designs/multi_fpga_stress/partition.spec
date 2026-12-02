# Partition spec for multi_fpga_stress (2 FPGAs: 0 and 1)
# Deliberately constructs EVERY multi-FPGA corner case:

# 1. Split 32-bit register u_core0.pc across FPGA 0 ([15:0]) and FPGA 1 ([31:16])
reg_rule u_core0.pc 0 15 0
reg_rule u_core0.pc 16 31 1

# Split u_core1.pc the opposite way too
reg_rule u_core1.pc 0 15 1
reg_rule u_core1.pc 16 31 0

# 2. Force 2-hop combinational path: u_hop0 (FPGA0) -> u_hop1 (FPGA1) -> u_hop2 (FPGA0) -> reg_b (FPGA0)
wire_rule hop_s0 0
wire_rule u_hop0 0
wire_rule hop_s1 1
wire_rule u_hop1 1
wire_rule hop_s2 0
wire_rule u_hop2 0
reg_rule reg_b 0 7 0

# 3. Force cross-FPGA gated clock: cg_en_q & clk_gated on FPGA0 -> gated_cnt on FPGA1
reg_rule cg_en_q 0 0 0
wire_rule clk_gated 0
reg_rule gated_cnt 0 7 1

# 4. Split sibling handshake logic across FPGAs
wire_rule u_req 0
wire_rule u_arb 1

# 5. Place SRAM blackbox on FPGA1, while mem_sum register lives on FPGA0
bb_rule u_mem_ 1
reg_rule mem_sum 0 7 0
