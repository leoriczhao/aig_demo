# FullVision 多 FPGA 方案 B 算法复杂度与亿门级瓶颈分析

> **结论先行**：在 **100M 门 / 32 片 FPGA / 10 万拍 / 128 核服务器** 量级下，多 FPGA 方案 B 的核心算法在理论带宽（`6.84 GB/s @ 0.5 MHz`，较每拍全采 DFF 压缩 **55.1×**）与核心算力上**完全可行**；但当前 Demo 实现存在 **4 个大规模必死项（P0 瓶颈）**——如果不优先解决，系统会在千万门级先于核心算法撞墙：
> 1. **Stage 2 模块级 SCC 坍缩与无节点级 COI 剪枝**：双向父子互连会导致所有模块坍缩为 1 个大循环 SCC，100M 门下 128 线程仅 `node_words` 就要吃掉 **`310.8 GB` 内存（直接 OOM）**；改用**跨模块位级 COI DAG 剪枝**后，PicoRV32 实测即便全量吐出 292 信号也能砍掉 **76% 的 DFF 次态冗余门**（总算力降 **12.5×**），典型 Debug 场景算力直降 **500×–5,366×**、内存缩进 L2/L3 缓存（`311 MB`）。
> 2. **文本 Trace 膨胀与全量 `.fvstate` 落盘**：Demo 文本 Trace 相对理论二进制膨胀 **186×**，导致 `replay_main` 单线程解析占去 **60%–81% 总耗时**；100M 门下全量二进制 `.fvstate` 落盘需 **`75.0 GB`**，必须改为**全二进制零拷贝 + 窗口协同流式化**（内存降至 **`1.54 GB`**，零中间落盘）。
> 3. **Stage 1 单核门速率比 Stage 2 慢 120×–500×，是绝对算力主瓶颈**：100M 门 × 10 万拍 @ 128 核下 Stage 1 需 **`130–299 s`**（优化后~2 分钟），而 COI 剪枝后的 Stage 2 仅需 **`~3 ms`** 算力（加新观测信号秒级响应，验证了两阶段解耦的数学必然性）；此外单片 3M 门的 Verilator 编译本身会在编译期撞墙。
> 4. **ASCII VCD 序列化将成为 COI 剪枝后 Stage 2 的新瓶颈**：PicoRV32 单线程下 ASCII VCD 格式化已占 Stage 2 耗时的 **44%**，大规模需切换二进制 FST/FSDB。

---

## 1. 符号体系与 PicoRV32 实测常数校准

所有外推模型均以本仓库真实开源基准 [picorv32_soc.v](../designs/picorv32_soc/picorv32_soc.v)（`num_fpgas=2`、`T=2,615` ticks、`W=64`、`M=41` 窗口）在本机 **Intel Core i5-12600KF**（8 物理核 / 16 线程，AVX2，10 MiB L2，20 MiB L3）上的实测数据为物理锚点。

### 1.1 核心符号定义

| 符号 | 含义 | PicoRV32 实测值 |
|---|---|---|
| $G$ | 综合后总门单元数（`synth_gtech` cells） | `13,293`（FPGA0: `11,187`，FPGA1: `2,106`） |
| $G_{\text{aig}}$ | Elab 模块 AIG 总 AND 门数（通常 $\approx 3\times G$） | `45,658`（7 模块，其中 `u_cpu` 占 `30,523`） |
| $R$ | 总寄存器位宽（DFF bits，通常占 $G$ 的 $6\%\text{–}12\%$） | `1,664`（FPGA0: `1,377`，FPGA1: `287`） |
| $\text{PI}, \text{BB}_{\text{out}}$ | 顶层输入 bit 数、Memory/黑盒读口输出 bit 数 | `PI = 4`，`BB_out = 128`（2R1W cpuregs + IMEM + DMEM） |
| $K, C$ | FPGA 片数、经 canonical 去重后的跨片切口总 bit 数 | `K = 2`，`C = 286` |
| $T, W, M$ | 总捕获拍数、Checkpoint 间隔、窗口数 $M = \lceil T/W \rceil$ | `T = 2,615`，`W = 64`，`M = 41` |
| $P$ | 离线宿主机并发物理核 / 线程数 | `8P / 16T`（外推取 `16 / 64 / 128`） |
| $I_{\text{scc}}, G_{\text{COI}}$ | 模块 SCC 收敛轮数、观测信号依赖锥（COI）AND 门数 | 模块级 `I_scc = 3`；位级 DAG `I_scc = 1` |

### 1.2 端到端实测分解与 Amdahl 定律校准

#### （1）端到端各阶段耗时（PicoRV32，2 FPGA，2,615 ticks）

| 阶段 | 实测耗时 | 峰值内存 / 产物大小 | 关键发现 |
|---|---|---|---|
| **Step 1**: Yosys（Elab AIG + 综合 + Partition） | `5.70–6.21 s` | `263.3 MiB` RSS；`.aag` `788 KiB` | 均摊 `~19.8 KiB/cell` |
| **Step 2**: 并行 Verilator 编译（2 片） | `4.38 s`（FPGA0 `3.94 s`） | `state_replay` `2.10 MiB`（FPGA0） | 均摊 `~192 B/cell` 可执行体 |
| **Step 4**: Python `trace_splitter.py` | `716 ms` | 输入 `raw_sparse.trace` **`26.96 MiB`** | **比 Stage 1+2 总和还慢 3×**（纯文本解析瓶颈） |
| **Step 5**: Stage 1 `replay_main`（16T 并行） | `197 ms`（FPGA0）/ `165 ms`（FPGA1） | `111.0 MiB` / `80.9 MiB` RSS | 见下方 Amdahl 分解：60%–81% 为串行文本加载 |
| **Step 6**: Stage 2 `multi_fpga_completion`（16T） | `27.7–29.0 ms` | `19.4 MiB` RSS；`merged.vcd` `1.11 MiB` | `7/7` 模块全激活，SCC 迭代 `123` 次（`3.00`/块） |

#### （2）Stage 1 线程扩展性与单核等效速率校准（[replay_main.cpp](../state_replay/src/replay_main.cpp)）

| 线程数 | FPGA 0（11,187 cells, 1,377 DFF） | FPGA 0 Peak RSS | FPGA 1（2,106 cells, 287 DFF） | FPGA 1 Peak RSS |
|---:|---:|---:|---:|---:|
| 1 | `280.39 ms` | `75.12 MiB` | `175.37 ms` | `65.25 MiB` |
| 2 | `230.06 ms` | `77.37 MiB` | `166.08 ms` | `66.12 MiB` |
| 4 | `190.53 ms` | `82.24 MiB` | `144.16 ms` | `68.12 MiB` |
| 8 | **`182.45 ms`** | `91.62 MiB` | `146.76 ms` | `72.62 MiB` |
| 16 | `207.39 ms` | `110.99 MiB` | `154.27 ms` | `80.88 MiB` |

- **Amdahl 串/并行分解**：
  - FPGA 0 8 核仅提速 `1.54×`，反推出单核并行复原耗时 $T_p(1) \approx (280.4 - 182.5)/(1 - 1/8) \approx \mathbf{111.9\text{ ms}}$，而串行文本 Trace 解析（`load_sparse_trace` 构建 `unordered_map<string, string>`）独吞 $T_s \approx \mathbf{168.5\text{ ms}}$（占比 **60%**）与 `~65 MiB` 堆内存！
  - 每个并行 `VerilatedContext` 仅增量占用 `(111.0 - 75.1)/15 ≈ 2.39 MiB/thread`，折合 **`~220 B / cell / thread`**。
- **Stage 1 单核门评估常数**：
  - **当前 Demo（含 `VerilatedVar` 字符串反射与 `unordered_map` 查找）**：
    $$R_{\text{S1,demo}} = \frac{11,187 \times 2,615}{0.1119\text{ s}} \approx \mathbf{0.261\text{ G-cell-ticks/s/core}}$$
  - **二进制直驱优化上限（去掉每拍 1,500+ 次字符串转换与哈希查表，直接指针读写 `Vdut` 成员）**：保守按 `2.3×` 计，取 $R_{\text{S1,opt}} \approx \mathbf{0.60\text{ G-cell-ticks/s/core}}$。

#### （3）Stage 2 核心算子微基准：L2/L3 vs DRAM 内存墙 & AVX2 & 4-State（[word_aig_simulator.hpp](../waveform_completion/include/word_aig_simulator.hpp)）

在真实 `picorv32_soc_u_cpu.aag`（`30,523` AND 门）及其平铺放大版本上，以 `g++ -O3 -march=native` 实测单核纯 AIG 求值速率：

| 工作集规模 | AND 门数 | 图（12B/门）+ 64b 状态 | 64b 2-State（标量） | AVX2 256b 2-State | AVX2 加速比 | 64b 4-State（Kleene 双轨） | 4-State 额外代价 |
|---|---:|---:|---:|---:|---:|---:|---:|
| **L2 驻留**（1× CPU） | `30.5 K` | `0.59 MiB` | **`73.9 G-gt/s`** (`0.87 ns/wg`) | **`188.7 G-gt/s`** | **2.55×** | **`49.1 G-gt/s`** | **1.51×** |
| **L3 驻留**（10×） | `305 K` | `5.91 MiB` | **`72.8 G-gt/s`** (`0.88 ns/wg`) | **`139.2 G-gt/s`** | **1.91×** | **`45.8 G-gt/s`** | **1.59×** |
| **DRAM 受限**（100×） | `3.05 M` | `59.1 MiB` | **`38.6 G-gt/s`** (`1.66 ns/wg`) | **`71.3 G-gt/s`** | 1.85× | **`28.1 G-gt/s`** | **1.37×** |
| **10M 门 DRAM**（330×） | `10.07 M` | `195 MiB` | **`40.7 G-gt/s`** (`1.57 ns/wg`) | **`51.2 G-gt/s`** | **1.26×** | **`27.3 G-gt/s`** | **1.49×** |

> **关键发现（缓存层次的决定性作用）**：
> 1. **Stage 2 单核门速率是 Stage 1 的 `120×–500×`**（64 位字并行一次算 64 拍，且顺序扫平铺 `WordAndGate` 数组对 CPU 预取极度友好）。
> 2. **模块级分片 + COI 剪枝的双重红利**：当活跃图超过 20 MiB L3 跌入 DRAM 时，64b 吞吐腰斩（`73 → 40 G-gt/s`），**AVX2 加速比从 `2.55×` 坍塌到 `1.26×`**（每门需读 12B 图 + 读写 96B SIMD 状态，撞死 DRAM 带宽墙）。而把工作集剪枝压缩回 L2/L3（`< 300K` 门）既砍掉 99% 门数，又保住满血缓存吞吐！
> 3. **4-State Kleene 双轨 `(val, unk)` 实际仅慢 `1.37×–1.59×`（并非 2×）**：因为 `WordAndGate` 的 12 字节图读取开销在两轨间完全摊销。

#### （4）实测发现：模块级 SCC 坍缩 vs 跨模块位级 COI DAG

在 PicoRV32 上实测当前 [multi_fpga_main.cpp](../waveform_completion/src/multi_fpga_main.cpp) 的过滤效果，暴露了一个**严重架构现象**：

- 即便指定 `--modules picorv32_soc.u_timer1`（仅 465 ANDs）或 `--signals u_cpu.reg_pc`（纯寄存器，0 ANDs），Stage 2 依然打印 **`Modules: 7/7 active, SCCs: 1 (cyclic: 1, total_scc_iters: 123)`**！
- **根因**：真实 SoC 中顶层（`picorv32_soc`）与子模块（`u_cpu`/`u_bus`/`u_timer`）几乎都是**双向端口互连**（父→子发请求、子→父回响应），导致**模块级依赖图把整颗芯片坍缩成一个巨型循环 SCC**，模块级剪枝完全失效！
- **实测跨模块位级（Bit-Level）图结构与真实 COI 比例**：遍历 7 个 `.aag` 与 561 条跨模块端口位连接后，发现**位级图是严格 DAG（0 个环，最大跨模块跳数 = 3）**，无需任何不动点迭代（$I_{\text{scc}}: 3 \to 1$），且真实 COI 占比惊人：

| 观测目标（PicoRV32，总计 45,658 ANDs） | 目标信号数 | 真实位级 COI AND 门数 | 占总门数比例 | 激活模块数 | 相对当前（`45,658 × 3`）算力削减 |
|---|---:|---:|---:|---:|---:|
| 单信号 `mmio_result` / `u_cpu.reg_pc` | 1 | **`0`** | `0.00%` | 1/7 | **∞（纯查表）** |
| 整模块 `u_bus.*` | 21 | **`140`** | `0.31%` | 3/7 | **`978×`** |
| 整模块 `u_timer1.*` | 4 | **`448`** | `0.98%` | 2/7 | **`306×`** |
| 整模块 `pcpi_div.*`（模块内原含 6,960 ANDs） | 23 | **`4`** | **`0.01%`** | 3/7 | **`34,244×`** |
| 整模块 `pcpi_mul.*`（模块内原含 5,263 ANDs） | 35 | **`2,119`** | `4.64%` | 3/7 | **`65×`** |
| 随机 10 个 Debug 信号（30 次中位数） | 10 | **`238`** | **`0.52%`** | — | **`576×`** |
| 随机 50 个 Debug 信号（30 次中位数） | 50 | **`2,795`** | `6.12%` | — | **`49×`** |
| **全量 292 个 RTL 信号（100% FullVision 全吐）** | **292** | **`10,921`** | **`23.92%`** | 7/7 | **`12.5×`** |

> **核心洞见**：为什么连 **100% 全量吐出所有 292 个 RTL 信号** 都只用到 `23.92%` 的 Elab AND 门？因为其余 **76.08%（`34,737` 个 AND 门）是纯粹驱动 DFF `D` 端的次态组合锥**，并未挂接任何可观测 RTL 信号——而 DFF 的下一拍值 `Q` 早已由 Stage 1 复原完毕，Stage 2 对这 76% 的门属于 100% 白算！

#### （5）当前 Demo 的产物膨胀审计（PicoRV32）

| 产物 | 当前实测体积 | 理论净二进制体积 | 膨胀倍率 | 根因 |
|---|---:|---:|---:|---|
| `raw_sparse.trace` | **`26.96 MiB`** | `145 KiB` | **`186×`** | ASCII 文本每拍重复写完整信号名 `testbench.dut.__fv_cut_out_xxx 0` |
| `fvstate/*.fvstate`（82 文件） | **`2.31 MiB`** | `544 KiB`（`1,664b × 2,615 / 8`） | **`4.3×`** | 82 个窗口文件**重复写入**同一份 1,664 个 DFF 的字符串符号表（元数据占 76%） |
| `merged.vcd` vs `golden.vcd` | `1.11 MiB` vs `554 KiB` | — | `2.0×` | 每窗口首拍强制全量 dump 以解除窗口间 diff 依赖（$W=64$ 共 41 次全量帧） |

---

## 2. 账本一：硬件在线采样带宽、存储与最优 $W^*$ 推导

### 2.1 复杂度模型与拐点公式

硬件每拍平均采样带宽（bits/tick）：

$$\text{BW}_{\text{B}}(W) = \underbrace{\text{PI} + \text{BB}_{\text{out}} + C}_{\text{逐拍常驻基线 } B_0} + \frac{R}{W}$$

- **全量每拍采 DFF（无 Stage 1）**：$\text{BW}_{\text{full}} = \text{PI} + \text{BB}_{\text{out}} + R$
- **方案 A（全局模型不拆片，零切口）**：$\text{BW}_{\text{A}}(W) = \text{PI} + \text{BB}_{\text{out}} + \frac{R}{W}$
- **压缩比**：$\eta = \dfrac{\text{BW}_{\text{full}}}{\text{BW}_{\text{B}}(W)}$；**方案 B 切口带宽代价**：$\gamma_{\text{cut}} = \dfrac{\text{BW}_{\text{B}}(W)}{\text{BW}_{\text{A}}(W)} = 1 + \dfrac{C}{\text{PI} + \text{BB}_{\text{out}} + R/W}$

定义**带宽收益拐点（Knee Point）**：令 Checkpoint 均摊带宽恰好等于常驻基线 $B_0$，得

$$W_{\text{knee}} = \frac{R}{\text{PI} + \text{BB}_{\text{out}} + C}$$

- 当 $W < W_{\text{knee}}$：Checkpoint 占主导，增大 $W$ 带宽近线性下降；
- 当 $W = 4 W_{\text{knee}}$：Checkpoint 占比降至 $20\%$，此后继续增大 $W$ 对总带宽边际收益微乎其微，却**线性增大流式内存 $O(W \cdot R)$ 并削减时间窗口并行度 $M = \lceil T/W \rceil$**；
- 约束 $W$ 的上下界为：**最优甜点区间**
  $$W^* \in \left[\max\!\left(64,\ W_{\text{knee}}\right),\ \min\!\left(4 W_{\text{knee}},\ \frac{K \cdot T}{4 P}\right)\right]$$
  （下界 64 兼顾 2-Pass 锚定开销 $<3\%$ 与 64-bit 字对齐；上界保证并行任务数 $K \cdot M \ge 4 P$ 以消除尾延迟）。

### 2.2 三个典型量级定量对比（$T = 100,000$ ticks）

采用工业级多 FPGA Emulator 典型参数（单片 VU19P/VP1902 约 `2.5–3.1M` ASIC 门，遵循 Rent 法则与 TDM 引脚约束）：

| 规模档位 | 关键参数（$G / R / K / C / W$） | 逐拍基线 $B_0$ | 均摊 Ckpt $R/W$ | **方案 B 总带宽**（实机速率） | 相对全采 DFF 压缩比 | 相对方案 A 切口代价 | 10 万拍原始二进制 Trace（vs 全采） | $W_{\text{knee}}$ / 推荐 $W^*$ |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| **小规模 SoC（100K 门）** | `100K / 10K / 2片 / 400 / W=64` | `1,040 b/t` | `156 b/t` | `1,196 b/t`（`0.30 GB/s @ 2MHz`） | **`8.9×`** | `1.50×` | `15 MB`（vs `133 MB`） | `10` / **`64`** |
| **中规模 SoC（10M 门）** | `10M / 800K / 4片 / 6K / W=256` | `14,704 b/t` | `3,125 b/t` | `17,829 b/t`（`2.23 GB/s @ 1MHz`） | **`45.4×`** | `1.51×` | `223 MB`（vs `10.1 GB`） | `54` / **`128–256`** |
| **大规模 SoC（100M 门）** | `100M / 6M / 32片 / 64K / W=512` | `97,792 b/t` | `11,719 b/t` | **`109.5 kb/t`**（**`6.84 GB/s @ 0.5MHz`**） | **`55.1×`** | **`2.41×`** | **`1.37 GB`**（vs `75.4 GB`） | `61` / **`256–512`** |

### 2.3 100M 门级 $W$ 扫描与权衡曲线（$K=32, R=6\text{M}, B_0=97.8\text{K}, T=100\text{K}, P=128$）

| $W$（拍） | 窗口数 $M$ | Stage 1 任务数 $K \cdot M$ | 总带宽 (kb/t) | 硬件速率 @ 0.5MHz | Ckpt 占比 | 协同流式缓冲（$\lceil P/K \rceil W R$） | 2-Pass 锚定额外开销 | 工程评价 |
|---:|---:|---:|---:|---:|---:|---:|---:|---|
| 16 | 6,250 | 200,000 | `472.8` | `29.55 GB/s` | `79.3%` | `0.05 GB` | `12.50%` | 硬件带宽超标 |
| 64 | 1,563 | 50,016 | `191.5` | `11.97 GB/s` | `48.9%` | `0.19 GB` | `3.12%` | 刚过拐点 |
| **256** | **391** | **12,512** | **`121.2`** | **`7.58 GB/s`** | **`19.3%`** | **`0.77 GB`** | **`0.78%`** | **推荐下界（低内存最优）** |
| **512** | **196** | **6,272** | **`109.5`** | **`6.84 GB/s`** | **`10.7%`** | **`1.54 GB`** | **`0.39%`** | **综合甜点 $W^*$** |
| 1024 | 98 | 3,136 | `103.7` | `6.48 GB/s` | `5.7%` | `3.07 GB` | `0.20%` | 带宽省不到 5%，内存翻倍 |
| 4096 | 25 | 800 | `99.3` | `6.20 GB/s` | `1.5%` | `12.29 GB` | `0.05%` | 收益枯竭，内存膨胀 8× |

> **对 Partitioner 的量化硬约束**：100M 门下 `C = 64K`（每片均摊 2K canonical cuts）使方案 B 带宽为方案 A 的 `2.41×`，对应 `6.84 GB/s`（单条 PCIe Gen4 x8 或机箱汇聚网络可承载）。若 Partitioner 切分质量差导致 $C > 500\text{K}$，带宽将暴涨至 `>35 GB/s` 撞穿采集通道——因此 **Min-Cut 目标、Canonical Driver 去重与反相归一化** 直接决定方案 B 的硬件可行性。

---

## 3. 账本二：Stage 1（Per-FPGA 状态复原）时间与空间复杂度

### 3.1 精确模型

- **并行执行时间**：
  $$T_{\text{S1}} = T_{\text{parse}} + \left(1 + \frac{2}{W}\right) \cdot \max\!\left(\frac{T}{P} \sum_{k=1}^{K} \frac{G_k}{R_{\text{S1}}},\ \frac{W \cdot \max_k G_k}{R_{\text{S1}}}\right)$$
  - 当总任务数 $K \cdot M \gg P$ 时，动态任务池（work-stealing）可跨片自动吞掉分片大小不均 $\beta = \max_k G_k / (G/K)$，仅剩单个最重窗口的尾延迟 $\frac{W \cdot \max_k G_k}{R_{\text{S1}}}$；
  - 前提是**彻底消除当前 `replay_main.cpp` 中 $O(T \cdot (B_0 + R/W))$ 的串行文本解析 $T_{\text{parse}}$**，改为按窗口偏移直接 `mmap` 读取二进制帧。
- **中间状态存储（全落盘 vs 窗口协同流式化）**：
  - **当前 Demo（全量落盘 `.fvstate`）**：$S_{\text{disk}} = \dfrac{T \cdot R}{8}$ Bytes（且当前每窗口重复写符号表会额外乘上 `2–4×`）；
  - **窗口协同流式化（Streaming Window Pipeline）**：调度器以**窗口 $m$ 为同步单元**派发 $K$ 片 Stage 1 任务，某窗口的 $K$ 片全部复原完毕后立刻喂给 Stage 2 计算并写出该窗口波形，随后立即释放该窗口状态内存。并发保留约 $B_{\text{win}} = \max(2, \lceil P / K \rceil)$ 个在飞窗口即可打满全部 $P$ 核：
    $$S_{\text{stream}} = \left\lceil \frac{P}{K} \right\rceil \cdot \frac{W \cdot R}{8}\ \text{Bytes}$$
- **仿真器常驻内存**：每个活跃线程持有 1 个分片的 `VerilatedContext`（实测 `~220 B/cell`），总内存 $S_{\text{verilator}} \approx P \cdot \dfrac{G}{K} \cdot 220\ \text{B}$。

### 3.2 三量级外推账本（$T = 100,000$ ticks）

| 规模档位 | 并发核 $P$ / 任务数 $K \cdot M$ | Stage 1 耗时（Demo `0.26G/c`） | **Stage 1 耗时（优化二进制 `0.60G/c`）** | `.fvstate` 全落盘体积 | **窗口协同流式内存**（降幅） | Verilator 并发内存（`220B/cell`） |
|---|---:|---:|---:|---:|---:|---:|
| **100K 门**（2 片, $W=64$） | `16` / `3,126` | `2.39 s` | **`1.04 s`** | `125 MB` | **`0.64 MB`**（**195×**） | `0.16 GB` |
| **10M 门**（4 片, $W=256$） | `64` / `1,564` | `59.87 s` | **`26.04 s`** | `10.00 GB` | **`410 MB`**（**24×**） | `32.78 GB` |
| **100M 门**（32 片, $W=512$） | `128` / `6,272` | `299.33 s` | **`130.21 s`**（~2.2 min） | **`75.00 GB`** | **`1.54 GB`**（**49×**） | **`81.96 GB`** |

> **工程警示**：如果同时不限制并发活跃窗口数（让 128 个线程各自乱序跑 128 个不同窗口），流式缓冲会退化成 $P \cdot W \cdot R / 8 = \mathbf{49.2\text{ GB}}$；因此流式调度**必须以“窗口优先、凑齐同窗 $K$ 片即消费”为调度原则**，才能锁死在 `1.54 GB`！

---

## 4. 账本三：Stage 2（Elab 模块 AIG 补全）时间与空间复杂度

### 4.1 精确模型

- **启动建图与剪枝（一次性）**：
  - 当前模块级 Tarjan SCC：$O(|V_{\text{mod}}| + |E_{\text{mod}}|)$（极快，但易坍缩成单一大环）；
  - 改进后跨模块位级 COI 反向 BFS + 拓扑排序：$O(|V_{\text{COI}}| + |E_{\text{COI}}|)$，对亿门级芯片中的 1,000 个 Debug 信号，仅需遍历 `~300K` 节点，耗时 `< 20 ms`。
- **核心求值时间**：
  $$T_{\text{S2,eval}} = \frac{T}{P \cdot R_{\text{S2}}(\text{SIMD},\ \text{WorkingSet})} \cdot \sum_{\text{scc}} I_{\text{scc}} \cdot G_{\text{scc}}^{\text{COI}}$$
  其中 $R_{\text{S2}}$ 直接取自第 1.2 节实测曲线：工作集 `< 20 MiB`（L2/L3 驻留）时 64b 为 `72.8 G-gt/s`、AVX2 为 `139.2 G-gt/s`；溢出到 DRAM 时跌至 `40.7 G-gt/s` / `51.2 G-gt/s`。
- **内存占用**：
  $$S_{\text{S2}} = \underbrace{12 \cdot G_{\text{active}}}_{\text{只读扁平图}} + \underbrace{P \cdot B_{\text{word}} \cdot G_{\text{active}}}_{\text{每线程求值状态}}$$
  （64b 2-State $B_{\text{word}}=8\text{ B}$；64b 4-State $B_{\text{word}}=16\text{ B}$；AVX2 2-State $B_{\text{word}}=32\text{ B}$）。

### 4.2 三量级外推对比：无 COI（现状）vs 位级 COI DAG vs AVX2 vs 4-State（$T = 100,000$ ticks）

| 规模档位（$G_{\text{aig}}$ / $P$） | 现状 Demo（无 COI，SCC×3，64b） | 现状 Stage 2 内存 | **位级 COI Full-RTL（25%，DAG×1）** | **位级 COI Debug（64b 2-State）** | **位级 COI Debug（AVX2 256b）** | **位级 COI Debug（64b 4-State）** | COI Debug 内存 |
|---|---:|---:|---:|---:|---:|---:|---:|
| **100K 门**（`0.3M` / `16T`） | `77 ms` | `42 MB` | `6.4 ms`（`12×`） | **`0.52 ms`**（`150×`） | `0.27 ms`（`287×`） | `0.80 ms` | `0.9 MB` |
| **10M 门**（`30M` / `64T`） | `3.46 s` | **`15.72 GB`** | `288 ms`（`12×`） | **`3.22 ms`**（**`1,073×`**） | `1.68 ms`（`2,052×`） | `4.99 ms` | **`78.6 MB`** |
| **100M 门**（`300M` / `128T`） | `17.28 s` | **`310.80 GB`（OOM!）** | `1.44 s`（`12×`） | **`3.22 ms`**（**`5,366×`**） | **`1.68 ms`**（**`10,260×`**） | **`4.99 ms`** | **`310.8 MB`** |

*(注：Debug 场景按典型调试观测 100 / 500 / 1,000 信号，对应 COI 分别约 `6K` / `150K` / `300K` AND 门，均完全驻留 L2/L3 缓存。)*

### 4.3 隐藏瓶颈警告：波形序列化 I/O（ASCII VCD 墙）

- 在 PicoRV32 单线程实测中，Stage 2 全量 292 信号耗时 `65.6 ms`，但过滤为 1 信号时骤降至 `36.4 ms`——也就是说 **ASCII VCD 文本格式化（`29.2 ms`）已占 Stage 2 单核耗时的 44%**，比全部 45,658 门×3 轮 AIG 求值（`< 6 ms`）慢了 **5 倍**！
- 外推到 100M 门 Debug（1,000 个 32-bit 信号 × 10 万拍，假设平均翻转率 10%）：
  - 核心 COI AIG 求值仅 **`3.2 ms`**；
  - 若写出 ASCII VCD，体积约 `~12 GB` 文本，仅格式化与落盘就需 **`10–30 s`**，彻底掩盖掉千倍加速的 AIG 引擎！
  - **结论**：生产级 Stage 2 必须直接输出**二进制波形格式（FST / FSDB）**，并利用 64-bit 字的 `val ^ (val << 1)` 硬件 `tzcnt` 位扫描直接定位跳变拍，避免按拍逐 bit 解包字符串。

---

## 5. 账本四：编译期一次性开销与综合边界

### 5.1 各编译环节复杂度与实测外推

| 编译环节 | 理论复杂度 | PicoRV32 实测（13.3K cells） | 10M 门（4 片）估算 | 100M 门（32 片）估算 | 并行性 & 瓶颈评估 |
|---|---|---|---|---|---|
| **1. Elab 模块 AIG 生成** | $O(G_{\text{aig}})$ | `< 1 s`（含在 Yosys `6.2s` 内） | `~1–3 min` | `~5–15 min` | **天然按模块完全并行**；按内容 hash 去重多核同构模块 `.aiger` 后磁盘与加载可再降 `4–16×` |
| **2. 常规综合 + $M_{\text{synth\_reg}}$** | $O(G \log G)$ | `~4 s`，`263 MiB` | `~10–30 min` | 商业综合集群 `1–3 hr` | 与真实 Emulator 现有综合流重合，增量成本仅在于记录 DFF 映射表 $M_{\text{synth\_reg}}$ |
| **3. 门级 Partition + `cut_table`** | $O(G \log G)$ | `< 1 s` | 复用现有 Partitioner | 复用现有 Partitioner | `partition_split` 切口提取与 canonical 去重为严格线性 $O(|E|)$ |
| **4. Stage 1 仿真器编译（Verilator）** | $O(G_k^{1.2\sim 1.5})$ | **`3.94 s`**（11K cells，`2.1 MiB`） | **`15–45 min`/片**（2.5M 门/片） | **`20–60 min`/片**（3.1M 门/片，32 片可并行） | **编译期最大风险点**：Verilator 对单模块 3M 门平铺 gtech 生成的 C++ 体积大、g++ 峰值内存可达 `20–50 GB` |

### 5.2 Stage 1 引擎编译墙的破局路线

- **短期（10M 门以内）**：Verilator 关闭重度优化（`-O1` / `--output-split` 拆分 C++ 编译单元并开 `-j` 并行编译），并保留层级结构减少单函数代码膨胀；
- **长期（100M 门商用规模）**：借鉴 Palladium / ZeBu 路线，将 Stage 1 物理门网表编译为**轻量扁平门级字节码 / 拓扑查表引擎（或 GPU/SIMD 专用门级仿真器）**——由于门级网表结构极其规整（仅基础门 + DFF），编译时间从小时级降至**秒级**，同时彻底绕开 C++ 编译器内存墙。

### 5.3 综合前后寄存器映射（$M_{\text{synth\_reg}}$）边界清单

| 综合优化类型 | FullVision 兼容策略 | 复杂度/实现代价 |
|---|---|---|
| 纯组合优化（`opt` / `abc` / LUT 映射 / 逻辑复制） | **完全放行**（Stage 2 彻底免疫） | `0` |
| DFF 常量折叠、等价合并、反相合并（`opt_dff`） | **放行**，在 $M_{\text{synth\_reg}}$ 中记录 `const` / `(target_dff, inv)` | $O(R)$ 线性查表 |
| Partitioner 扇出复制 DFF（1-to-N） | **放行**，按最小 `fpga_id` 选唯一 canonical copy | $O(R)$ |
| 死寄存器裁剪（`opt_clean`） | 默认对带 `fv_reg_id` 的 DFF **加保活**；显式裁剪时标 `unobservable` | 极小面积开销（`< 0.5%`） |
| 跨寄存器 Retiming / 不可逆 FSM 重编码 / SRL 折叠 | **FullVision 模式下显式禁用** | 保证 Elab AIG 时序边界不变量 |

---

## 6. 账本五：全链路瓶颈总览与演进优先级路线图

```mermaid
flowchart LR
    HW["硬件在线采集<br/>100M门 @ W=512<br/>6.84 GB/s (压缩 55x)<br/>OK - 带宽可控"] --> IO["Trace 解包与流式缓冲<br/>现状: 文本膨胀186x + 75GB落盘<br/>[P0 必死项 #2]<br/>目标: 二进制 + 流式 1.54 GB"]
    IO --> S1["Stage 1: Per-FPGA 复原<br/>100M门 100K拍 @ 128核<br/>130s (优化) / 299s (Demo)<br/>[P0 算力主瓶颈 + 编译墙 #3]"]
    S1 --> S2["Stage 2: Elab AIG 补全<br/>现状: 310GB OOM / SCCx3 17s<br/>[P0 必死项 #1]<br/>COI DAG后: 3.2ms / 311MB"]
    S2 --> VCD["波形输出<br/>现状: ASCII VCD (占44%耗时)<br/>[P1 瓶颈 #4]<br/>目标: 二进制 FST / FSDB"]
```

### 按「大规模阻塞度」排序的补全优先级

| 优先级 | 缺口项 | 阻塞量级 | 预期量化收益 | 建议在 Demo 中的验证方式 |
|---|---|---|---|---|
| **P0-1** | **跨模块位级 COI DAG 剪枝**（替换模块级 SCC 整块求值） | **10M 门必死**（100M 门 `310 GB` OOM） | 内存降 **1,000×**；Debug 算力降 **500×–5,366×**；连全量吐出也降 **12.5×**（消除 76% D-pin 冗余门） | 在 [multi_fpga_main.cpp](../waveform_completion/src/multi_fpga_main.cpp) 中实现位级反向 COI BFS + 扁平化拓扑求值，在 PicoRV32 上对比全量与单信号耗时 |
| **P0-2** | **全链路二进制 Trace + 符号表外置 + 窗口协同流式化** | **10M 门必死**（文本膨胀 186×，`.fvstate` 落盘 `75 GB`） | 消除 `trace_splitter` 与 Stage 1 文本解析的 60%–81% 串行耗时；中间存储从 `75 GB` 降至 `1.54 GB` | `.fvstate` 拆分独立 `schema.fvmeta`（立省 76% 体积），`replay_main` 改为直接指针读写二进制帧 + 窗口流式管道 |
| **P0-3** | **Stage 1 二进制直驱 & 大规模编译扩展性评估** | **10M–100M 门主耗时**（占离线时间 `>99%`） | 去掉每拍 `VerilatedVar` 字符串反射后 Stage 1 提速 **2–3×**；长远评估轻量平铺门级仿真引擎替代 Verilator | 在 `replay_main.cpp` 中缓存原生指针/位宽消除 `std::string` 分配，实测 PicoRV32 Stage 1 提速比 |
| **P1-1** | **Stage 2 波形输出切换二进制 FST**（+ 64b 位扫描跳变检测） | COI 剪枝后立刻暴露为 Stage 2 新瓶颈 | 消除 ASCII 字符串拼接，Stage 2 端到端再提速 **3–5×**，波形体积降 **5–10×** | 接入轻量 `fstapi`（GTKWave 同源库）与 `tzcnt` 批量跳变扫描 |
| **P1-2** | **4-State（`X`/`Z`）Kleene 双轨位并行** | 验证初始化/未复位态、三态总线场景刚需 | 实测算力仅增加 **`1.5×`**（远低于直观 2×），彻底消除 PicoRV32 上 37,640 拍 `x` 跳过项 | 在 `WordAIGState` 增加 `(val, unk)` 双轨模式，Stage 1 评估 4-state 仿真开关 |
| **P1-3** | **综合 $M_{\text{synth\_reg}}$ 退化映射**（常量/反相/等价合并） | 打开完整 `opt_dff` 节省 FPGA FF 资源时必需 | 允许后端放开 `opt_dff` 优化而不破坏 `reg_placement_map` | 在 Yosys 流程中放开 `opt_dff` 并追踪等价寄存器映射表 |
| **P2** | **匿名 `generate` 命名对齐 / Memory 阵列内容回溯 / 硬件 RLE-XOR 增量压缩** | 不影响核心架构扩展性 | 进一步提升硬件有效压缩比与 Debug 便利性 | 随真实芯片 bring-up 按需迭代 |
