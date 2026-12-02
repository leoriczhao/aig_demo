# Realistic 2-FPGA Partition Spec for PicoRV32 (RV32IM) SoC
# Exercises real multi-FPGA boundaries on a full industrial RV32IM processor:
#   - 32-bit PicoRV32 PC (`u_cpu.reg_pc`) split across FPGA0 ([15:0]) and FPGA1 ([31:16])
#   - Hardware multiplier (`pcpi_mul`) on FPGA0, hardware divider (`pcpi_div`) on FPGA1
#   - Bus decoder (`u_bus`) on FPGA1 -> natural single-cycle multi-hop CPU <-> Bus handshake
#   - Cross-FPGA gated clock: ICG & u_timer0 on FPGA0 -> u_timer1 on FPGA1
#   - Split Memories: cpuregs + IMEM ROM on FPGA0, byte-WE DMEM SRAM on FPGA1

# Split 32-bit CPU PC across FPGA0 & FPGA1
reg_rule u_cpu.reg_pc 0 15 0
reg_rule u_cpu.reg_pc 16 31 1

# Put PicoRV32 hardware divider submodule & SoC bus decoder on FPGA1
reg_rule u_cpu.genblk2.pcpi_div 0 63 1
cell_rule pcpi_div 1
wire_rule u_bus 1
cell_rule u_bus 1

# Cross-FPGA gated clock: ICG & u_timer0 on FPGA0, u_timer1 on FPGA1
reg_rule timer_cg_q 0 0 0
wire_rule clk_timer 0
reg_rule u_timer0.count 0 31 0
reg_rule u_timer1.count 0 31 1
cell_rule u_timer1 1

# Split Memories: cpuregs & IMEM on FPGA0, byte-WE DMEM SRAM on FPGA1
bb_rule u_mem_cpuregs 0
bb_rule u_mem_imem 0
bb_rule u_mem_dmem 1

# Remaining CPU core & MMIO regs on FPGA0
default_fpga 0
