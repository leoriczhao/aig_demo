# Realistic 2-FPGA Partition Spec for rv32_soc
# Naturally exercises ALL multi-FPGA Scheme B challenges:
#   - 32-bit PC split across FPGA0 ([15:0]) & FPGA1 ([31:16])
#   - CPU <-> Bus single-cycle multi-hop combinational path (FPGA0 -> FPGA1 -> FPGA0)
#   - Cross-FPGA gated clock (clk_timer on FPGA0 -> u_timer1 on FPGA1)
#   - Split IMEM (FPGA0) & DMEM (FPGA1) blackbox memories

# Split 32-bit CPU PC across FPGA0 & FPGA1
reg_rule u_cpu.pc 0 15 0
reg_rule u_cpu.pc 16 31 1
reg_rule u_cpu.load_wait 0 0 0

# Place decode & regfile on FPGA0, ALU & Bus on FPGA1 -> creates natural 2-hop FPGA0->FPGA1->FPGA0!
wire_rule u_cpu.u_decode 0
reg_rule u_cpu.u_regfile 0 31 0
wire_rule u_cpu.u_alu 1
cell_rule u_cpu.u_alu 1
wire_rule u_bus 1
cell_rule u_bus 1

# Cross-FPGA gated clock: ICG & u_timer0 on FPGA0, u_timer1 on FPGA1
reg_rule timer_cg_q 0 0 0
wire_rule clk_timer 0
reg_rule u_timer0.count 0 31 0
reg_rule u_timer1.count 0 31 1
cell_rule u_timer1 1

# Split Memories: IMEM ROM on FPGA0, DMEM SRAM on FPGA1
bb_rule u_mem_imem 0
bb_rule u_mem_dmem 1

# MMIO output regs & remaining control glue on FPGA0
reg_rule mmio_sum 0 31 0
reg_rule mmio_sig 0 31 0
default_fpga 0
