# FullVision Demo 架构设计

FullVision Demo 验证 FPGA-based Emulator 的**离线全波形补全**架构：运行期仅采集最小驱动集与稀疏 Checkpoint 状态，离线并行复原逐拍寄存器状态并基于 AIG 重算全部组合逻辑，生成与原始 RTL 层次一致的完整 VCD。

---

## 1. 两条核心流水线

### 1.1 单 FPGA 两阶段流水线（`orchestrator/pipeline.py`）

```text
RTL (.v)
  │
  ▼  [编译期: Yosys + signal_mapper.so]
  ├─► emu 网表 (*_emu.v, 保留黑盒/统一 Memory 后端) ──► iverilog + VPI ──► 稀疏 Trace (每 K 拍全量 DFF + 逐拍 PI/黑盒输出)
  ├─► 离线 gtech 网表 (*_gtech.v, 黑盒切为 Pseudo-PI) ──► Stage 1 (Verilator 多线程窗口状态复原) ──► 逐拍完整状态 Trace
  └─► 全局 AIG (*.aag) + 映射 (*_mapping.json)        ──► Stage 2 (waveform_completion / mockturtle) ──► 完整层次化 VCD
```

**已支持特性**：
- 多层次模块递归追踪（`record_rtl_signals`）与嵌套 `$scope/$upscope` VCD 重建；
- 多时钟、双边沿、门控时钟、寄存器分频时钟与原生异步复位（`dfflegalize` + 2-Pass Checkpoint 锁定 + Phase 1/2 两相注入）；
- RTL Memory 自动抽取（`emu_mem_sync` / `emu_mem_async` / `emu_mem_multi`）与黑盒 IP 输出切割（`cut_blackboxes`）。

### 1.2 多 FPGA 方案 B 流水线（`orchestrator/multi_fpga_pipeline.py`）

采用**物理视图（Stage 1）与逻辑视图（Stage 2）解耦**设计，详见 [multi_fpga_design.md](multi_fpga_design.md)：
- **前端 `elab`**：在 `flatten` 前通过 `emit_elab_module_aigs` 为每个模块实例独立导出 `<hier_path>.aag` 与 `signal_map.json`，并给每个 DFF bit 打稳定属性 `(* fv_reg_id *)`；
- **常规综合 + 后置门级 Partition**：常规综合后经 `partition_split` 切分出 `fpga_0..N-1_gtech.v`、`cut_table.json` 与 `reg_placement_map.json`；
- **Stage 1（$N$ 片 × $M$ 窗口零通信并行）**：各片独立运行 Verilator 复原器（支持 `--clock-cuts` 与 `--fvstate-dir`），直出 64 拍转置位图 `.fvstate`；
- **Stage 2（$M$ 窗口并行）**：`multi_fpga_completion` 按 `reg_placement_map.json` 聚合寄存器状态，经 Tarjan SCC 拓扑与 **64-bit 字并行不动点迭代**求值模块 AIG，窗口并行输出跳变去重 VCD 片段并顺序拼接为单一层次化 `merged.vcd`。

---

## 2. 信号映射契约（单 FPGA `*_mapping.json`）

```json
{
  "aig_info": {
    "num_inputs": 21,
    "num_latches": 10,
    "num_outputs": 52,
    "num_ands": 248,
    "max_var": 279
  },
  "signals": {
    "u_core0.alu_out": {
      "width": 8,
      "type": "and",
      "is_sampled": false,
      "bits": [
        {"bit": 0, "aig_node": 120, "inverted": false, "node_type": "and"}
      ]
    }
  }
}
```

多 FPGA 模块级 `signal_map.json`、`cut_table.json`、`reg_placement_map.json` 与二进制 `.fvstate` 契约见 [multi_fpga_design.md](multi_fpga_design.md)；算法复杂度建模与千万/亿门级瓶颈外推分析见 [complexity_analysis.md](complexity_analysis.md)。

---

## 3. 目录与模块职责

| 目录 / 文件 | 职责 |
|---|---|
| `compiler/yosys_plugin/` | Yosys 插件 `signal_mapper.so`：单 FPGA 5 个 Pass（`record_rtl_signals`、`extract_memories`、`expose_latches`、`cut_blackboxes`、`write_signal_map`）+ 多 FPGA 2 个 Pass（`emit_elab_module_aigs`、`partition_split`） |
| `compiler/` | `synthesis.ys` 综合脚本与 `yosys_runner.py` 封装 |
| `emu_framework/mem/` | 统一 Memory 后端模型：`emu_mem_sync.v`、`emu_mem_async.v`、`emu_mem_multi.v` |
| `runtime/vpi/` | `trace_collector.c` -> `trace_collector.vpi`（`cbReadOnlySynch` 稳态稀疏采样） |
| `state_replay/` | Stage 1 通用 Verilator 多线程复原驱动 `replay_main.cpp` 与 `runner.py`（支持单 FPGA 文本输出及多 FPGA `--clock-cuts` / `.fvstate` 输出） |
| `waveform_completion/` | C++17 Stage 2 引擎：`waveform_completion`（单 FPGA mockturtle）与 `multi_fpga_completion`（多 FPGA 64-bit 字并行模块 AIG + Tarjan SCC） |
| `orchestrator/` | `pipeline.py`（单 FPGA）、`multi_fpga_pipeline.py`（多 FPGA）、`trace_splitter.py`（Trace 解包与 `pre_edge`/`post_settle` 对齐）、`verify.py`（层次化 VCD 校验） |
| `designs/` | 验证用例：`simple_alu`（CI 极速冒烟）与 `picorv32_soc`（真实开源 PicoRV32 RV32IM SoC 全特性基准，覆盖单/多 FPGA） |
| `tests/` & `scripts/` | 单元测试、构建脚本 `build_all.sh`、CI 集成脚本 `ci_integration.sh` 与打包脚本 `package.sh` |
