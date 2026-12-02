# FullVision 多 FPGA 离线波形补全架构设计

> **状态**：已实现并完成端到端 Golden VCD 验证（基于真实编译流：`elab` 按模块产出布尔函数 AIG 与 `signal_map` → 常规综合流程 → 后置门级 Partition）  
> **适用范围**：FPGA-based Emulator 多 FPGA 方案 B（按 FPGA 独立分区复原状态 + 按 RTL 模块 AIG 补全组合波形 + 离线合并层次化 VCD）

---

## 1. 背景与总体架构（物理视图与逻辑视图解耦）

### 1.1 真实编译流特征与核心洞察

在单 FPGA 版本的 [fullvision_demo](file:///home/leoric/code/aig_demo/fullvision_demo/compiler/synthesis.ys) 中，综合、AIG 构建与 RTL 信号映射都在同一 Yosys 进程中完成。而在真实多 FPGA Emulator 编译流中，有三个决定性的工程环节：

1. **前端 `elab` 按模块产出布尔函数 AIG 与 `signal_map.json`**：
   - 每个模块实例对应一个 `NetlistAigContext`，独立写出 `<module>.aiger` 并在 `signal_map.json` 中记录该模块的 `hier_path`、`aig_stats` 与信号映射；
   - 模块内每个 RTL 信号 bit 映射为该模块 AIG 中的一个布尔函数节点，其逻辑锥在模块边界截断，PI 集合为：**本模块 `input_port`、本模块 `reg_output`、黑盒 `blackbox_output` 以及子模块实例输出端口**；
2. **中段常规综合流程（Synthesis）**：
   - 在 `elab_gtech` 上执行 `flatten`、组合逻辑优化（`opt` / `abc` / `techmap`）、时钟/复位合法化（如门控转 CE、`dfflegalize`）与寄存器优化（`opt_dff`），产出综合后的全局门级网表 `synth_gtech`；
3. **后置门级 Partition**：
   - Partitioner 在 `synth_gtech` 上将 cell 划分到 `FPGA_0 .. FPGA_{N-1}`，切口可落在任意门级线与组合逻辑内部，允许单拍多跳折返（如 `FPGA0 -> FPGA1 -> FPGA0`）、逻辑复制与多 bit 寄存器跨片打散。

基于以上事实，多 FPGA FullVision 采用**物理视图（Stage 1）与逻辑视图（Stage 2）彻底解耦**的双层架构：

```mermaid
flowchart TD
    RTL["RTL 源码 (.v / .sv)"] --> ELAB["1. Elab 前端工具"]
    ELAB --> EGTECH["elab_gtech<br/>(每个 DFF 带稳定 fv_reg_id)"]
    ELAB --> MAIG["按模块拆分的 Elab AIG<br/>(context_i.aiger + signal_map.json)"]

    EGTECH --> SYNTH["2. 常规综合流程 (Synthesis)<br/>(flatten / opt / abc / techmap / dfflegalize)"]
    SYNTH --> SGTECH["全局 synth_gtech 网表"]
    SYNTH --> MSYNTH["M_synth_reg<br/>(elab_reg -> synth_dff | const | inv)"]

    SGTECH --> PART["3. 后置门级 Partitioner"]
    PART --> FG0["fpga_0_gtech.v<br/>(含 __fv_cut_in_*)"]
    PART --> FG1["fpga_k_gtech.v<br/>(含 __fv_cut_in_*)"]
    PART --> CUT["cut_table.json<br/>(跨片切口采样清单)"]
    PART --> MPART["M_part_reg<br/>(synth_dff -> fpga_k local_dff)"]

    MSYNTH --> RMAP["reg_placement_map.json<br/>(= M_synth_reg ∘ M_part_reg)"]
    MPART --> RMAP

    FG0 --> S1_0["Stage 1: replay_fpga_0<br/>(M 个 Checkpoint 窗口并行)"]
    FG1 --> S1_1["Stage 1: replay_fpga_k<br/>(M 个 Checkpoint 窗口并行)"]
    CUT --> TRACE["硬件 / 仿真 Sparse Trace<br/>(逐拍 PI/BB/Cut + 每 K 拍本地 DFF)"]
    TRACE --> S1_0
    TRACE --> S1_1

    S1_0 --> AGG["窗口级状态聚合<br/>(按 reg_placement_map 汇总 DFF)"]
    S1_1 --> AGG
    RMAP --> AGG
    TRACE --> AGG

    AGG --> S2["Stage 2: 按模块 Elab AIG 求值<br/>(M 个时间窗口并行 + 层次 SCC 不动点收敛)"]
    MAIG --> S2

    S2 --> VCDW["各窗口层次化 VCD 片段<br/>(vcd_win_0..M-1.tmp, 跳变去重)"]
    VCDW --> MERGE["顺序拼接落盘 -> merged.vcd"]
```

### 1.2 Stage 1 多 FPGA 选型对比（不可能三角）

在 Stage 1 设计中，**空间拆片**（每片只编/装 $1/N$ 网表）、**硬件零切口采样**、**离线零通信全速并行**构成不可能三角，最多同时满足两项：

| 方案 | 满足目标 | 硬件是否逐拍采切口 | Stage 1 并行形态 | 适用场景 |
|---|---|---|---|---|
| **方案 A（全局模型 + 时间分窗）** | 零切口 + 零通信 | **不需要** | 仅 $M$ 窗口时间并行 | 单机编得过、装得下整颗 SoC `Vdut` 的中小规模设计 |
| **方案 B（分片独立复原，本定稿）** | 空间拆片 + 零通信 | **必须逐拍采**（canonical 去重） | **$N$ 片 × $M$ 窗口零通信全并行** | 亿门级多 FPGA SoC，离线吞吐最优（`\|Cut\| << \|DFF\|`） |
| **方案 C（分片 Lock-Step 协同）** | 空间拆片 + 零切口 | **不需要** | $M$ 窗口并行，窗口内 $N$ 片逐拍/逐跳 Barrier 通信 | 硬件彻底不能采切口且单机装不下全局模型时（离线吞吐掉 1~2 数量级） |

### 1.3 双视图解耦带来的核心收益

| 工程难题 | 物理视图耦合做法（按 FPGA 物理切口切 AIG） | 本定稿架构（Stage 1 按 FPGA 分片 + Stage 2 用 Elab 模块 AIG） |
|---|---|---|
| **AIG 分片与物理切口对齐** | 须重跑 $N$ 次 `aigmap`（路线 A）或维护匿名 `gtech_net -> aig_lit` 并切割全局 AIG（路线 B） | **彻底免按 FPGA 切 AIG**：直接使用 `elab` 产出的模块级 AIG，免疫下游任意组合优化、逻辑复制与门级切分 |
| **跨片组合切口与单拍多跳** | Stage 1 与 Stage 2 均需处理跨片组合切口 | **完全收口到 Stage 1**：仅用于保证每片独立复原出的 `reg_output(f)` 精确；Stage 2 对物理切口与多跳零感知 |
| **多 bit RTL 信号跨片打散** | 须维护全部组合信号的 bit 级跨片归属表，并在 VCD 合并时做多片 bit 级拼接 | **组合信号天然完整不打散**：仅在 Stage 1→2 边界维护轻量寄存器映射 `reg_placement_map`，VCD 合并**零 bit 级拼接** |
| **超大规模 SoC 内存与按需调试** | 单张扁平全局 AIG 易撑爆内存 | 模块 AIG 天然按层次分片；只看局部模块时按需加载相关模块 AIG 即可 |

---

## 2. 常规综合流程约束与后置门级切分策略

### 2.1 `elab` 到 `Partition` 之间的常规综合流程（Pass 兼容性矩阵）

由于 Stage 2 的模块 AIG 在 `elab` 阶段就已冻结为 `f(input_port, reg_output, blackbox_output, submod_output)`，常规综合流程对**组合逻辑**可以任意放开优化，但对**时序单元与黑盒边界**必须严格分类管控：

| 综合 Pass 类别 | 典型 Pass | 策略 | 原因与工程要求 |
|---|---|---|---|
| **纯组合逻辑优化** | `opt_expr`、`opt_merge`、`techmap`、`abc`、LUT 映射、逻辑复制 | **完全放行（零影响）** | 仅改写组合逻辑结构、不改变 DFF 稳态语义；Stage 2 直接用 Elab AIG 算回全部 RTL 组合信号，免疫一切组合改写与删除 |
| **DFF 输入端合法化** | 门控时钟转 CE、`dfflegalize`（保留原生异步复位原语） | **完全放行** | 仅改变 DFF 的 `D`/`CE`/`C` 驱动形态，不改变每拍 `Q` 的稳态语义；只需确保 `fv_reg_id` 属性继续挂在该 DFF 上 |
| **需追踪的命名/DFF 变换** | `flatten`、`opt_dff`（常量消除、等价/反相合并）、`opt_clean` 死寄存器裁剪 | **放行但必须产出 $M_{\text{synth\_reg}}$** | `elab` 给每个 DFF bit 分配不可变唯一 ID（`fv_reg_id`）；综合期记录 `elab_reg -> (synth_dff, inv) \| const(0/1)`；对用户需观测的死寄存器加 `(* keep *)` 保活（或显式标注 `unobservable`） |
| **黑盒 / Memory 边界** | `memory_extract`、`memory_map`、黑盒裁剪 | **边界必须与 `elab` 一致** | 凡在 `elab` 中计入 `blackbox_output` 的 Memory/IP，综合期不得拆散或静默删除；大 RAM 的 `memory_extract` 应在 `elab` 建 AIG 之前完成 |
| **破坏时序边界的变换** | `fsm_recode`（状态机重编码）、无映射 `retiming`、不可逆 `shregmap`/SRL 折叠、改变 `Q` 语义的 `async2sync` | **禁止关闭** | 会导致 `elab` 中的 `reg_output` 在 `synth_gtech` 中失去物理一一对应关系，破坏 Elab AIG 的 PI 支撑集 |

> **两段式接力映射**：寄存器总映射表由常规综合与门级 Partition 两段串联生成：
> $$\text{reg\_placement\_map} = M_{\text{synth\_reg}}(\text{elab\_reg} \to \text{synth\_dff}) \circ M_{\text{part\_reg}}(\text{synth\_dff} \to (\text{fpga}_k,\ \text{local\_dff}))$$
> **保守快速落地方案**：若初期不想在综合工具里实现 `opt_dff` 等价传递表 $M_{\text{synth\_reg}}$，可先在综合阶段对所有 `elab` DFF 启用“禁删禁合并（保留 `fv_reg_id`）”，只放开全部组合优化，后期再按需打开 `opt_dff` 追踪以节省 FF 资源。

### 2.2 Stage 1 物理切分：5 类跨片边界处理规则

在常规综合产出 `synth_gtech` 后，门级 Partitioner 为每个 cell 分配 `fpga_id`。所有跨片连线按驱动与扇出属性分为 5 类：

| 类别 | 判定条件 | 处理策略 |
|---|---|---|
| **1. 全局顶层 PI** | 顶层输入端口（含主时钟、外部复位）扇出至多片 | 广播为各消费片的本地 PI，不视为跨片切口；硬件/仿真全局只采 1 份，离线分发到各片 trace |
| **2. 普通跨片数据切口** | DFF `Q` 或组合门 `Y` 在 `FPGA_src`、消费端在 `FPGA_dst` (`src != dst`) | 复用 [CutBlackboxesPass](file:///home/leoric/code/aig_demo/fullvision_demo/compiler/yosys_plugin/signal_mapper.cc#L1023-L1129) 范式：目的片提升为顶层 Pseudo-PI `__fv_cut_in_<cut_id>`；源片在驱动线加 `(* keep *)` 锚点防止 `opt_clean` 误删驱动锥 |
| **3. 黑盒 / Memory 输出** | `emu_mem_*` 或用户黑盒实例归属单片 `FPGA_m`，其输出扇出至其他片 | 复用同一 `probe_path` 或视作来自 `FPGA_m` 的切口，避免重复布线采样 |
| **4. 跨片时钟 / 异步复位切口** | 跨片连线在目的片进入任一 DFF 的 `C`（时钟）或 `R/S`（异步复置位）脚 | **高危边界**：编译期优先由 Partitioner 复制时钟/门控逻辑到各消费片；若无法复制，静态标注 `is_clock_cut` / `is_arst_cut` 供 Stage 1 特殊调度（见 3.3 节） |
| **5. 逻辑复制门（Replication）** | Partitioner 为减小切口将同一组合门或 DFF 复制到多片 | 不产生跨片切口；若是复制 DFF，在 `reg_placement_map` 中确定性选最小 `fpga_id` 为唯一 canonical copy |

**切口采样去重与极性归一化**：
- **Canonical Driver 去重**：若 `FPGA_0` 上某根线同时扇出到 `FPGA_1`、`FPGA_2`、`FPGA_3`，在硬件 `cut_table.json` 中只占 **1 个采样通道**，离线解包时广播分发到目标片的 `__fv_cut_in_*`。
- **互补极性归一化**：若同一驱动网线 `u` 与其反相 `~u` 同时跨片，只采集正相 `u`，目的片局部取反，节省一半切口采样带宽。

### 2.3 Stage 2 逻辑分片：复用 Elab 模块级 AIG 及 2 个必改/必防坑点

Stage 2 不再对 AIG 做物理切分，直接消费 `elab` 产出的 `signal_map.json` 与模块 `.aiger` 文件。针对当前 `elab` `SignalMapper` 实现中已确认的 **2 个实际坑点**，必须做如下修复与兜底：

#### 坑点 1：父模块 AIG 中子模块实例输出也被标成 `input_port`
- **根因**：`NetToAig` 对没有可分解 driver 的网线做 fallback 时，只有 `IsUserBlackBox()` 标为 `blackbox_output`，非黑盒子模块实例的输出被统一标成了 `input_port`。若 Stage 2 盲信 `type == "input_port"`，会把子模块输出误当成外部硬件 trace PI 去查表，导致全部失配或填 0。
- **双层对策**：
  1. **编译侧建议修改（推荐，改动极小）**：在 `elab` `SignalMapper` 中为非黑盒子模块实例输出增加明确分类 `submod_output`，并记录 `source_inst` 与 `source_port`；
  2. **离线侧结构化兜底（不改 `elab` 也能运行）**：Stage 2 加载 `signal_map.json` 时，结合模块层次树（`hier_path`）与端口连接表重新分类每个 context 的 PI：
     - 仅 **root context** 中非任何子实例驱动的 `input_port` → **外部全局 PI（从 trace 注入）**；
     - 非 root context 的模块输入端口 → **绑定父模块对应实参 net 的求值结果**；
     - 父模块中绑定到子实例输出端口的 `input_port` → **绑定子模块对应输出端口的求值结果**（标记为 `submod_output`，绝不从 trace 查表）。

#### 坑点 2：同一 `module` 多次实例化时 `<module>.aiger` 同名覆盖写
- **根因**：`ProcessNetlist` 会为每次实例化创建独立 `NetlistAigContext`，但 `WriteAigerFiles` 按 `<module_name>.aiger` 落盘，导致后写的实例覆盖先写的实例。一旦不同实例带有不同 `parameter`、常量端口传播或非确定性遍历顺序，先写实例在 `signal_map.json` 中记录的 AIG node ID 将与被覆盖后的 `.aiger` **静默错位**，造成波形静默出错。
- **双层对策**：
  1. **立即修复（正确性优先）**：`WriteAigerFiles` 改为按唯一 **`context_id` 或转义后的 `hier_path`** 命名（如 `top__u_core0.aiger`、`top__u_core1.aiger`），并在 `signal_map.json` 的每个 context 中显式增加 `"aiger_file"` 字段；
  2. **后续容量优化（多核复用）**：对同模块多实例计算 AIG 拓扑与端口映射的内容 hash（SHA-256 / 规范化签名），仅当两实例 AIG 结构与节点编号 **100% 一致**时，将 `aiger_file` 指向同一份去重模板文件。

> **设计决策归档（为何放弃路线 A/B 对 AIG 做物理切分）**：若采用路线 A（分片重映射）或路线 B（切割全局 AIG），即使在 `gtech -> aigmap` 不引入 `abc` 重构时路线 B 可证明无锥泄漏，但仍强依赖 `gtech_net -> global_aig_lit` 匿名线对齐、后端不能做跨门组合优化、且须做复杂的组合信号 bit 级 VCD 拼装。利用 `elab` 已有的模块级布尔函数 AIG 后，上述问题全部被上游不变量消解。

---

## 3. 跨片组合切口（含单拍多跳）的采沿与注入时序一致性

虽然 Stage 2 已与物理切口解耦，但 **Stage 1（各片 Verilator 独立状态复原）仍运行在物理切分后的 `fpga_k_gtech.v` 上**，跨片组合切口与单拍多跳的时序一致性直接决定复原出的 `reg_output(f)` 是否 100% 精确。

### 3.1 单拍多跳（`FPGA0 -> FPGA1 -> FPGA0`）在 Stage 1 中的无环解耦证明

考虑典型单拍 2 跳组合折返路径（无真实组合环）：

```text
[FPGA0] Reg_A(Q) ──► comb0 ──► cut_01 ──► [FPGA1] comb1 ──► cut_10 ──► [FPGA0] comb2 ──► Reg_B(D)
                                                    └────────────────────────► Reg_C(D) [FPGA1]
```

定义每个全局采样 tick $f$ 记录的是**该拍时钟沿生效、且所有跨片跳数（$H$ 跳）完全收敛后的稳态值** $S(f)$（对应仿真中 [trace_collector.c](file:///home/leoric/code/aig_demo/fullvision_demo/runtime/vpi/trace_collector.c#L236-L281) 的 `cbReadOnlySynch`）：

1. **tick $f-1$ 结束时（两片各自稳定）**：
   - `FPGA0` 内 `Reg_A` 为 $Q_A(f-1)$，切口输入 `__fv_cut_in_10` 保持 $\text{cut}_{10}(f-1)$，`comb2` 已稳定为 $D_B(f-1) = \text{comb}_2(\text{cut}_{10}(f-1), Q_A(f-1))$；
   - `FPGA1` 内切口输入 `__fv_cut_in_01` 保持 $\text{cut}_{01}(f-1)$，`comb1` 已稳定为 $D_C(f-1)$。
2. **tick $f$ 到来时（两片完全独立并行执行 [replay_main.cpp](file:///home/leoric/code/aig_demo/fullvision_demo/state_replay/src/replay_main.cpp#L742-L785) 两相注入）**：
   - **Phase 1（仅翻转时钟 + `dut->eval()`）**：`FPGA0` 的 `Reg_B` 锁存 $D_B(f-1)$；`FPGA1` 的 `Reg_C` 锁存 $D_C(f-1)$ —— 与原单片 DUT 完全等价；
   - **Phase 2（注入 tick $f$ 的非时钟 PI + `__fv_bb_*` + `__fv_cut_in_*` + `dut->eval()`）**：`FPGA0` 注入已采集的 $\text{cut}_{10}(f)$ 使 `comb2` 稳定到 $D_B(f)$；`FPGA1` 注入 $\text{cut}_{01}(f)$ 使 `comb1` 稳定到 $D_C(f)$，为 tick $f+1$ 做好准备。

**结论**：由于每一跳的收敛稳态值都已固化在 tick $f$ 的切口 trace 中，**任意 $H$ 跳的跨片组合 DAG（含多轮折返）在 Stage 1 离线复原时天然无环解耦，不需要任何片间通信或迭代**。

### 3.2 硬件采样相位规范（Post-Settle vs Pre-Edge 差 1 拍）

真实多 FPGA Emulator 中，Emulation Clock Controller（ECC）在每个 DUT 时钟拍内会先跑完 $H$ 轮 TDM 传输，待跨片组合逻辑收敛后再触发下一拍 `dut_clk`。硬件采口存在两种常见实现，必须在离线解包层严格区分：

| 采样模式 | 硬件采样时机 | 原始样本语义 | 离线对齐规则 |
|---|---|---|---|
| **Post-Settle（默认推荐）** | tick $f$ 的 $H$ 轮 TDM 全部收敛后（End-of-TDM，对齐仿真 `cbReadOnlySynch`） | 样本 $f$ 即为 $\text{cut\_in}(f)$ | **0 偏移**，直接写入 `frame[f]` |
| **Pre-Edge Shadow FF** | 用与 `dut_clk` 同沿的影子寄存器在时钟沿 $f$ 瞬间锁存已收敛的 `cut_in` | 样本 $f$ 实际是上一拍收敛值 $\text{cut\_in}(f-1)$ | 解包时做 **`-1 tick` 左移对齐**（`frame[f-1].cut_in = raw[f]`），且运行末尾必须补采 1 拍收敛稳态 |

> **配置项约定**：在 trace 文件头或解包配置中显式声明 `cut_sample_phase: post_settle | pre_edge`，杜绝硬件与离线工具之间差 1 拍的静默错位。

### 3.3 跨片派生/门控时钟与异步复位边界处理

1. **跨片门控/派生时钟（现有 `replay_main.cpp` 必补缺口）**：
   - 若 `clk_gated = clk & cg_en` 在 `FPGA0` 生成并跨片驱动 `FPGA1` 的 DFF 时钟脚，而 `replay_main.cpp` 只把顶层 `--clk` 放入 `clk_sig_indices`，则 `clk_gated` 与数据切口会在 Phase 2 **同时写入并单次 `eval()`**，造成零保持时间穿透（锁存到 tick $f$ 新数据而非 $f-1$ 旧数据）。
   - **定稿策略（两层保障）**：
     - **主策略（编译期）**：门控/分频时钟逻辑随全局时钟树**跨片复制到各消费片**（真实 Emulator 标准做法，消除跨片时钟切口与偏斜）；
     - **兜底策略（离线期）**：切分完成后对每片 `fpga_k_gtech.v` 做 `DFF.C` 扇入锥静态分析，将驱动本地 DFF 时钟脚的 `__fv_cut_in_*` 标记 `is_clock_cut: true`，自动并入该片 `replay_main` 的 `clk_sig_indices`（走 Phase 1 翻转，并在 2-Pass Checkpoint 锁定时初始化 `prev_clk_vals`）。
   - **显式禁止/告警场景**：若 `FPGA0` 上某 DFF 产生的分频时钟 `clk_div` 与同一主时钟 `clk` 驱动的快时钟数据同时跨片进入 `FPGA1` 且由 `clk_div` 采样，存在 Verilog NBA delta 级顺序依赖，编译期直接发出错误/告警并强制复制 `clk_div` 逻辑。
2. **异步复位切口（`arst`）**：
   - 在 Phase 1 保持上一拍值、Phase 2 更新新值：同步于沿的 `assert`（Phase 2 立即拉复位）与 `deassert`（Phase 1 仍在复位态、Phase 2 释放）均与 RTL 语义一致；非时钟沿 tick（`any_clk_changed == false`）的异步复位变化在单次 `eval()` 中即时生效。
3. **2-Pass Checkpoint 锁定与统一 Tick 网格**：
   - [replay_main.cpp](file:///home/leoric/code/aig_demo/fullvision_demo/state_replay/src/replay_main.cpp#L667-L713) 的 2-Pass Latch Lock 在引入 `__fv_cut_in_*` 后继续成立：Pass 1 注入 checkpoint 时刻全部 PI/切口/本地 Latch 并 `eval()` 同步所有 `__Vtrigprevexpr`，Pass 2 回写本地 Latch 并 `eval()` 稳定所有多跳组合锥；
   - **所有 FPGA 必须对齐同一全局 Tick 时间轴**（统一多时钟事件集合或统一 `tick_period`），不允许各片各自按局部时钟独立打时间戳。

---

## 4. 寄存器级映射、模块 AIG 调度与 VCD 合并方案

### 4.1 寄存器级跨片映射：`reg_placement_map.json`

由于组合 RTL 信号已在 `elab` 模块 AIG 中保持完整，跨片 bit 级打散问题收敛为**仅针对寄存器（`reg_output`）的 bit 级归属追踪**（规模通常比全网线小 1~2 个数量级）。

**后端优化与切分期间的 5 条寄存器追踪规范**：

| 寄存器变换场景 | 必须记录的映射语义 | 备注 |
|---|---|---|
| **多 bit 寄存器跨片拆分**（如 `pc[15:0]` 在 `FPGA0`，`pc[31:16]` 在 `FPGA1`） | 按连续 bit 切片分别指向 `(fpga_id, local_dff_name, local_lsb)` | Stage 1 采样与复原仅面向本地物理 DFF 切片，脱离原 RTL 向量名 |
| **常量折叠（`opt_dff`）** | `source: "constant"`, `value: "0" / "1"` | 离线聚合时直接填常量，无需采样 |
| **等价合并 / 反相合并** | `source: "fpga"` 指向合并后的目标物理 DFF，附 `inv: true/false` | 避免重复采样，保证波形一致 |
| **死寄存器（Dead DFF）** | 后端对 `elab` 寄存器加保活约束，防止被 `opt_clean` 删除；若显式允许删除则标 `source: "optimized"` | 保护用户仅用于 debug 观测的寄存器 |
| **Partitioner 复制 DFF** | 从多份副本中按最小 `fpga_id` 选唯一 canonical copy | 调试模式可开启多副本一致性交叉校验 |

> **硬约束**：`elab` 到 `Partition` 之间**禁止不带等价映射的跨寄存器 Retiming**，否则会破坏 `elab` 模块 AIG 的时序状态边界。

**`reg_placement_map.json` Schema 示例**：

```json
{
  "num_fpgas": 2,
  "registers": {
    "top.u_core0.pc": {
      "width": 32,
      "lsb": 0,
      "slices": [
        { "bits": [0, 15],  "source": "fpga", "fpga_id": 0, "local_dff": "__fv_ff_p0_12", "local_lsb": 0, "inv": false },
        { "bits": [16, 30], "source": "fpga", "fpga_id": 1, "local_dff": "__fv_ff_p1_4",  "local_lsb": 0, "inv": false },
        { "bits": [31, 31], "source": "constant", "value": "0" }
      ]
    }
  }
}
```

### 4.2 Stage 2 模块级 AIG 调度（修正“纯从外到内单遍求值”）

由于父模块 AIG 中把子模块输出当作不透明 PI，模块间的真实组合数据流同时包含三种方向：
- **向下**：父模块驱动子模块 `input_port`；
- **向上**：子模块组合输出驱动父模块（如 `assign top_flag = u_sub.out_a & u_sub.out_b`）；
- **横向折返**：兄弟模块经父模块组合互连（如 `u_core0.req -> top -> u_bus.req -> u_bus.gnt -> top -> u_core0.gnt`，端口级无环，但模块级成环 `u_core0 <-> top <-> u_bus`）。

因此，**单纯“从外到内单遍逐层求值”在存在子模块组合输出或兄弟互连时会算出过时值**。Stage 2 必须采用**层次端口依赖图 + SCC 缩点拓扑 + 不动点迭代**调度：

1. **构建实例级端口连接图（编译期/启动期一次性完成）**：
   - 每个 `NetlistAigContext`（按唯一 `hier_path` 标识）为一个节点；
   - 若 context $A$ 的某出力/内部 net 经端口连接驱动 context $B$ 的某 `input_port` 或 `submod_output`，连有向边 $A \to B$（并记录位级连接对 `(A.sig, B.pi)`）。
2. **Tarjan SCC 缩点与拓扑排序**：
   - 将实例图缩点为 DAG；各无环 SCC 按拓扑序**仅求值 1 遍**。
3. **模块级环（多节点 SCC）内部的不动点迭代（Fixed-Point Iteration）**：
   - 对大小 $> 1$ 的 SCC（例如 `top <-> u_core0 <-> u_bus`），在同一 tick $f$ 内按序循环求值 SCC 内各模块并传播端口变化，直到所有跨模块端口值**本轮无任何 bit 变化**即收敛退出（合法同步电路通常 2~3 轮收敛；设安全上限 `max_iters = 2 * |SCC| + 2`，超限则报真实组合环错误）。
   - 优化：使用 **64-bit 字并行 AIG 仿真（一次打包 64 个 tick 到 `uint64_t`）**，不动点收敛判定只需做按位 XOR 归约，开销极低。
4. **按需调试剪枝（`--module` / `--signals`）**：
   - 给定用户关注的目标信号/模块集合 $T$，在实例端口依赖图上从 $T$ 做反向可达遍历，只加载并运行可达的最小模块子集 $R(T)$（及其所需的 `reg_output` / `input_port` / `blackbox_output`），其余模块完全跳过。

### 4.3 并行流水线与 VCD 合并落盘

端到端离线流水线的并行与串行边界明确如下：

```text
[阶段 A：稀疏 Trace 分流]
  原始 hw_raw_trace ──► 按各片本地 PI + __fv_bb_* + __fv_cut_in_* + 本地 DFF 拆出 sparse_0..N-1.trace
                         (若硬件为 pre_edge 模式，在此执行 -1 tick 偏移对齐)

═══════════════ 二维完全并行（N 片 FPGA × M 个 Checkpoint 窗口）═══════════════
[阶段 B：Stage 1 — 分片状态复原]
  每个 (FPGA_k, Window_m) 独立运行 replay_fpga_k（Verilator）
  ──► 产出紧凑二进制 state_fpga_k_win_m.fvstate（1 bit/bit 打包，仅含本片本地 DFF 逐拍值）

═══════════════ 时间窗口级完全并行（M 个窗口并行，可再叠加模块分组）═══════════
[阶段 C：Stage 2 — 窗口内状态聚合 + 模块 AIG 求值 + 层次化 VCD 块生成]
  对每个 Window_m（独立进程/线程）：
    1. 按 reg_placement_map.json 聚合 N 份 state_fpga_0..N-1_win_m.fvstate
       + 该窗口的顶层 input_port 与 blackbox_output
    2. 按 4.2 节 SCC 拓扑 + 不动点调度求值目标模块 AIG
    3. 按 [vcd_writer.cpp] ScopeNode 规则输出窗口 VCD 片段 vcd_win_m.tmp：
       - 所有多 bit 信号直接整信号输出，零 bit 级拼接；
       - 窗口首拍输出全量信号值（解除窗口间 diff 依赖）；
       - 窗口内后续各拍仅输出发生跳变的信号（Value-Change Dedup，大幅压缩 VCD 体积）；
       - 默认隐藏 __fv_ff_* / __fv_bb_* / __fv_cut_*（提供 --dump-cuts 供硬件 bring-up 排查）。

═══════════════ 离线期唯一串行终点（纯顺序磁盘 I/O）═══════════════════════════
[阶段 D：最终单一 VCD 文件拼接]
  顺序拼接：VCD Header ($scope/$var/$enddefinitions) + vcd_win_0.tmp + ... + vcd_win_{M-1}.tmp
  ──► 最终单一完整层次化 merged.vcd
```

---

## 5. 核心数据契约汇总与分阶段验证计划

### 5.1 核心接口契约清单

| 产物文件 | 产出阶段 | 消费阶段 | 核心内容 |
|---|---|---|---|
| `<hier_path>.aiger` + `signal_map.json` | `elab` | Stage 2 | 按实例防覆盖命名的模块 AIG、模块 `hier_path`、信号 bit 到 AIG literal 映射、修正后的 PI 分类（`input_port` / `reg_output` / `blackbox_output` / `submod_output`） |
| `fpga_k_gtech.v` | 门级 Partition | Stage 1 编译（Verilator） | 第 $k$ 片离线复原网表（黑盒与跨片输入均已切为顶层 Pseudo-PI） |
| `cut_table.json` | 门级 Partition | 硬件采样 / Trace 分流 / Stage 1 | Canonical driver 去重后的跨片切口清单、采样相位（`post_settle`/`pre_edge`）、`is_clock_cut`/`is_arst_cut` 标志 |
| `reg_placement_map.json` | 常规综合 + Partition（两段接力） | Stage 1→2 聚合器 | $M_{\text{synth\_reg}} \circ M_{\text{part\_reg}}$：`elab` 寄存器 bit 到 `(fpga_k, local_dff, bit, inv)` / `constant` 的完整归属表 |
| `state_fpga_k_win_m.fvstate` | Stage 1 | Stage 2 | 紧凑 bit-packed 逐拍本地 DFF 状态帧 |
| `merged.vcd` | Stage 2 + 顺序拼接 | 用户波形查看器 | 与原始 RTL 层次一致、屏蔽物理切分痕迹的完整 VCD |

### 5.2 代码实现映射与二进制格式

| 模块 | 实现文件 | 核心实现要点 |
|---|---|---|
| **M1 + M3：Yosys 多 FPGA Pass** | [multi_fpga_passes.cc](file:///home/leoric/code/aig_demo/fullvision_demo/compiler/yosys_plugin/multi_fpga_passes.cc) | `emit_elab_module_aigs`（多实例克隆防覆盖、打 `(* fv_reg_id *)`、输出 `<hier>.aag` 与 `signal_map.json`）+ `partition_split`（`-spec` / 均衡切分、canonical 去重与反相归一化、`-replicate_clocks`、`is_clock_cut` 静态检测） |
| **共享 64 拍转置二进制格式** | [fvstate.hpp](file:///home/leoric/code/aig_demo/fullvision_demo/waveform_completion/include/fvstate.hpp) | `FVST` v1：Header + 信号符号表 + `timestamps[F]` + 64 拍分块转置位图 `words[ceil(F/64) * num_bits]`（每字第 `t` 位对应块内第 `t` 拍），供 Stage 1 `.fvstate` 与 `.fvpi` 共用 |
| **M4：Trace 解包与分流器** | [trace_splitter.py](file:///home/leoric/code/aig_demo/fullvision_demo/orchestrator/trace_splitter.py) | 支持 `post_settle`（0 偏移）与 `pre_edge`（Shadow FF `-1 tick` 对齐），拆分 `sparse_fpga_k.trace` 与 `global_pi_bb_win_m.fvpi` |
| **M5：Stage 1 分片复原器** | [replay_main.cpp](file:///home/leoric/code/aig_demo/fullvision_demo/state_replay/src/replay_main.cpp) | 新增 `--clock-cuts`（并入 Phase 1 与 2-Pass 锁定）及 `--fvstate-dir` / `--fpga-id`（每窗口直出 `.fvstate`） |
| **M6：Stage 2 模块 AIG 引擎** | [word_aig_simulator.hpp](file:///home/leoric/code/aig_demo/fullvision_demo/waveform_completion/include/word_aig_simulator.hpp)、[multi_fpga_main.cpp](file:///home/leoric/code/aig_demo/fullvision_demo/waveform_completion/src/multi_fpga_main.cpp) | `build/multi_fpga_completion`：实例端口依赖图 + Tarjan SCC 拓扑 + 64-bit 字并行不动点收敛 + `--modules`/`--signals` 过滤 + 窗口跳变去重 VCD 拼接 |
| **端到端编排与开源基准 SoC** | [multi_fpga_pipeline.py](file:///home/leoric/code/aig_demo/fullvision_demo/orchestrator/multi_fpga_pipeline.py)、[picorv32_soc.v](file:///home/leoric/code/aig_demo/fullvision_demo/designs/picorv32_soc/picorv32_soc.v) | 一键驱动 7 步多 FPGA 流水线并执行全信号 Golden VCD 严格校验 |

### 5.3 验证矩阵与复现命令

基于真实开源 **PicoRV32 (RV32IM)** 模块化 SoC（`designs/picorv32_soc`，包含完整 `picorv32` + 硬件乘除法器 `pcpi_mul`/`pcpi_div` + `soc_bus` + 双门控时钟定时器 `u_timer0`/`u_timer1` + 2R1W `cpuregs`/IMEM/字节写使能 DMEM 三组自动抽取 `emu_mem_multi` 黑盒，总计 7 个 Elab 模块 AIG / **45,658** AND 门 / **1,664** DFF bits / **13,293** 综合单元，内置斐波那契 + `MUL`/`DIV`/`REM` + `SB`/`LW` + 门控双定时器固件 `mmio_result == 0x0000D04B`）已通过以下全量 0 mismatch 校验：

1. **多 FPGA 2 片（`post_settle` + `is_clock_cut` 兜底）**：跨片拆分 `u_cpu.reg_pc[15:0]`/`[31:16]`、`pcpi_mul` vs `pcpi_div`、`u_bus`（CPU↔Bus 多跳折返与双向组合 SCC）、跨片门控时钟 `clk_timer -> u_timer1`、`cpuregs`/`imem` vs `dmem` 黑盒（共 286 条 canonical cuts），257 层次化信号 × 2,615 拍 = **634,415 known 2-state checks，0 mismatch**（Stage 1：`190.9 ms` / `165.9 ms`；Stage 2：`28.9 ms`）；
2. **Pre-Edge Shadow FF 对齐（`--cut-sample-phase pre_edge`）**：`-1 tick` 左移对齐复原，**634,415 checks，0 mismatch**（Stage 2：`28.1 ms`）；
3. **时钟门控锥复制（`--replicate-clocks`）**：自动复制跨片门控逻辑门，**634,415 checks，0 mismatch**（Stage 2：`30.4 ms`）；
4. **单 FPGA 两阶段严格回归（`pipeline.py --strict`）**：225 有效信号 × 2,615 拍 = **558,775 known 2-state checks，0 differences**（Stage 1：`77.0 ms`）。

```bash
cd fullvision_demo

# 多 FPGA 方案 B 验证 (可附加 --cut-sample-phase pre_edge 或 --replicate-clocks)
python3 orchestrator/multi_fpga_pipeline.py \
    --dut designs/picorv32_soc/picorv32_soc.v \
    --testbench designs/picorv32_soc/testbench.v \
    --top picorv32_soc \
    --output-dir output/picorv32_soc_multi_fpga \
    --num-fpgas 2 \
    --partition-spec designs/picorv32_soc/partition.spec \
    --extract-memories \
    --framework-src emu_framework/mem/emu_mem_sync.v \
    --framework-src emu_framework/mem/emu_mem_multi.v \
    --tick-period 5000 \
    --checkpoint-interval 64

# 单 FPGA 两阶段严格验证
python3 orchestrator/pipeline.py \
    --extract-memories \
    --framework-src emu_framework/mem/emu_mem_sync.v \
    --framework-src emu_framework/mem/emu_mem_multi.v \
    --tick-period 5000 \
    --checkpoint-interval 64 \
    --strict
```
