#!/usr/bin/env python3
"""
FullVision Demo Pipeline - 完整流水线

流程:
1. RTL综合 -> gtech网表 + AIGER + 信号映射JSON
2. 生成信号列表 (从JSON映射)
3. 仿真生成golden VCD + 提取trace
4. 波形补全
5. 验证
"""

import subprocess
import sys
import json
from pathlib import Path
from dataclasses import dataclass, field
from typing import List, Optional
import logging
import time

logging.basicConfig(
    level=logging.INFO,
    format='%(asctime)s - %(levelname)s - %(message)s'
)
logger = logging.getLogger(__name__)

# 项目根目录
PROJECT_ROOT = Path(__file__).parent.parent


@dataclass
class PipelineConfig:
    """流水线配置"""
    # RTL文件
    dut_file: Path
    testbench_file: Path
    top_module: str

    # 输出目录
    output_dir: Path

    # 工具路径
    yosys_path: str = "yosys"
    iverilog_path: str = "iverilog"
    vvp_path: str = "vvp"
    verilator_path: str = "verilator"
    waveform_completion_path: Optional[Path] = None

    # 两阶段间隔采样配置 (checkpoint_interval > 1 启用稀疏采样 + Stage 1 Verilator 并行状态复原)
    tick_period: int = 0
    checkpoint_interval: int = 1
    replay_threads: int = 0
    clocks: str = "clk"
    target_signals: Optional[str] = None

    # 黑盒 / emu_framework 统一存储后端配置
    blackbox_stubs: List[Path] = field(default_factory=list)
    framework_sources: List[Path] = field(default_factory=list)
    extract_memories: bool = False
    extract_mem_min_bits: int = 256

    # 验证存在差异时是否判定失败 (CI使用)
    strict_verify: bool = False

    def __post_init__(self):
        if self.waveform_completion_path is None:
            self.waveform_completion_path = PROJECT_ROOT / "build" / "waveform_completion"

    @property
    def use_two_stage(self) -> bool:
        return self.checkpoint_interval > 1 or self.tick_period > 0

    @property
    def has_blackboxes(self) -> bool:
        return len(self.blackbox_stubs) > 0 or self.extract_memories

    @property
    def emu_netlist_file(self) -> Path:
        return self.output_dir / "aig" / f"{self.top_module}_emu.v"

    @property
    def netlist_file(self) -> Path:
        return self.output_dir / "aig" / f"{self.top_module}_gtech.v"

    @property
    def aig_file(self) -> Path:
        return self.output_dir / "aig" / f"{self.top_module}.aag"

    @property
    def mapping_file(self) -> Path:
        return self.output_dir / "aig" / f"{self.top_module}_mapping.json"

    @property
    def signal_list_file(self) -> Path:
        return self.output_dir / "aig" / f"{self.top_module}_signals.txt"

    @property
    def sparse_trace_file(self) -> Path:
        return self.output_dir / "traces" / f"{self.top_module}_sparse.trace"

    @property
    def trace_file(self) -> Path:
        return self.output_dir / "traces" / f"{self.top_module}.trace"

    @property
    def replay_build_dir(self) -> Path:
        return self.output_dir / "replay_build" / self.top_module

    @property
    def completed_vcd(self) -> Path:
        return self.output_dir / "vcd" / f"{self.top_module}_completed.vcd"

    @property
    def golden_vcd(self) -> Path:
        return self.output_dir / "vcd" / f"{self.top_module}_golden.vcd"


class FullVisionPipeline:
    """FullVision完整流水线"""

    def __init__(self, config: PipelineConfig):
        self.config = config
        self._setup_directories()

    def _setup_directories(self):
        """创建输出目录结构"""
        for subdir in ["aig", "traces", "vcd"]:
            (self.config.output_dir / subdir).mkdir(parents=True, exist_ok=True)

    def step1_synthesis(self) -> bool:
        """
        步骤1: RTL综合
        调用yosys将Verilog转换为gtech网表、AIGER和信号映射JSON
        """
        logger.info("=" * 50)
        logger.info("Step 1: RTL Synthesis (Verilog -> gtech + AIG + Mapping)")
        logger.info("=" * 50)

        # 使用yosys_runner.py
        sys.path.insert(0, str(PROJECT_ROOT / "compiler"))
        from yosys_runner import YosysRunner

        runner = YosysRunner(yosys_path=self.config.yosys_path)
        success = runner.synthesize(
            dut_file=self.config.dut_file,
            top_module=self.config.top_module,
            output_netlist=self.config.netlist_file,
            output_aig=self.config.aig_file,
            output_mapping=self.config.mapping_file,
            blackbox_files=self.config.blackbox_stubs if self.config.blackbox_stubs else None,
            output_emu_netlist=self.config.emu_netlist_file if self.config.has_blackboxes else None,
            extract_memories=self.config.extract_memories,
            extract_mem_min_bits=self.config.extract_mem_min_bits,
            verbose=True
        )

        if not success:
            logger.error("Synthesis failed")
            return False

        logger.info(f"  Netlist: {self.config.netlist_file}")
        logger.info(f"  AIG:     {self.config.aig_file}")
        logger.info(f"  Mapping: {self.config.mapping_file}")
        return True

    def step2_generate_signal_list(self) -> bool:
        """
        步骤2: 从JSON映射生成信号列表
        供VPI插件和trace提取使用
        """
        logger.info("=" * 50)
        logger.info("Step 2: Generate Signal List from Mapping")
        logger.info("=" * 50)

        try:
            with open(self.config.mapping_file, 'r') as f:
                mapping = json.load(f)

            # 生成信号列表 - 只包含需要采样的信号 (inputs + latches + blackbox输出Pseudo-PI)
            sampled_signals = []
            for name, info in mapping['signals'].items():
                if info.get('is_sampled', False):
                    width = info['width']
                    sig_type = info['type']
                    trace_name = f"testbench.dut.{name}"
                    probe_path = info.get('probe_path')
                    probe_name = f"testbench.dut.{probe_path}" if probe_path else trace_name
                    sampled_signals.append((probe_name, width, sig_type, trace_name))

            # 写入信号列表文件 (两阶段模式附加 input/latch 类型; 黑盒读口附加第4列别名)
            with open(self.config.signal_list_file, 'w') as f:
                for probe_name, width, sig_type, trace_name in sampled_signals:
                    if probe_name != trace_name:
                        f.write(f"{probe_name} {width} {sig_type} {trace_name}\n")
                    elif self.config.use_two_stage:
                        f.write(f"{probe_name} {width} {sig_type}\n")
                    else:
                        f.write(f"{probe_name} {width}\n")

            logger.info(f"  Generated signal list with {len(sampled_signals)} signals")
            logger.info(f"  Signal list: {self.config.signal_list_file}")

            # 统计
            input_count = sum(1 for _, _, t, _ in sampled_signals if t == 'input')
            latch_count = sum(1 for _, _, t, _ in sampled_signals if t == 'latch')
            bb_count = sum(1 for p, _, _, tr in sampled_signals if p != tr)
            logger.info(f"  Inputs: {input_count} (incl. {bb_count} blackbox outputs), Latches: {latch_count}")

            return True

        except Exception as e:
            logger.error(f"Failed to generate signal list: {e}")
            return False

    def step3a_rtl_simulation(self) -> bool:
        """
        步骤3a: 原始RTL仿真
        生成golden VCD (包含所有DUT内部信号)
        """
        logger.info("=" * 50)
        logger.info("Step 3a: Original RTL Simulation -> Golden VCD")
        logger.info("=" * 50)

        # 使用配置的testbench
        testbench = self.config.testbench_file
        if not testbench.exists():
            logger.error(f"Testbench not found: {testbench}")
            return False

        # 编译原始RTL
        vvp_file = self.config.output_dir / "sim_rtl.vvp"
        logger.info("Compiling original RTL...")

        compile_cmd = [
            self.config.iverilog_path,
            "-o", str(vvp_file),
            "-g2012",
            "-I", str(self.config.dut_file.parent.resolve()),
            f'-DGOLDEN_VCD_FILE="{self.config.golden_vcd}"',
            "-DGOLDEN_VCD",
            str(testbench),
            str(self.config.dut_file)
        ] + [str(p) for p in self.config.framework_sources]

        logger.info(f"  DUT: {self.config.dut_file} (original RTL)")
        logger.info(f"  Testbench: {testbench}")
        result = subprocess.run(compile_cmd, capture_output=True, text=True)
        if result.returncode != 0:
            logger.error(f"RTL compilation failed: {result.stderr}")
            return False

        # 运行RTL仿真
        logger.info("Running RTL simulation...")
        run_cmd = [self.config.vvp_path, str(vvp_file)]

        result = subprocess.run(
            run_cmd,
            capture_output=True,
            text=True,
            cwd=str(self.config.output_dir)
        )

        if result.returncode != 0:
            logger.warning(f"RTL simulation warning: {result.stderr}")

        # 检查golden VCD
        if not self.config.golden_vcd.exists():
            logger.error("Golden VCD not generated")
            return False

        logger.info(f"  Golden VCD: {self.config.golden_vcd}")
        return True

    def step3b_gtech_simulation(self) -> bool:
        """
        步骤3b: gtech网表仿真 + VPI采集trace
        VPI采集inputs和latches的值
        """
        logger.info("=" * 50)
        logger.info("Step 3b: gtech Netlist Simulation -> Trace (VPI)")
        logger.info("=" * 50)

        # VPI插件路径
        vpi_path = PROJECT_ROOT / "runtime" / "vpi"
        vpi_module = vpi_path / "trace_collector.vpi"

        if not vpi_module.exists():
            logger.error(f"VPI module not found: {vpi_module}")
            logger.info("Please build VPI module first:")
            logger.info(f"  cd {vpi_path} && make")
            return False

        # 使用配置的testbench (同一个testbench包含VPI调用)
        testbench = self.config.testbench_file
        if not testbench.exists():
            logger.error(f"Testbench not found: {testbench}")
            return False

        # 编译gtech网表
        vvp_file = self.config.output_dir / "sim_gtech.vvp"
        logger.info("Compiling gtech netlist...")

        vpi_output_trace = (
            self.config.sparse_trace_file if self.config.use_two_stage else self.config.trace_file
        )

        compile_cmd = [
            self.config.iverilog_path,
            "-o", str(vvp_file),
            "-g2012",
            f'-DTRACE_SIGNAL_LIST="{self.config.signal_list_file}"',
            f'-DTRACE_OUTPUT_FILE="{vpi_output_trace}"',
        ]
        if self.config.use_two_stage:
            compile_cmd.extend([
                f"-DTRACE_TICK_PERIOD={self.config.tick_period}",
                f"-DTRACE_CHECKPOINT_INTERVAL={self.config.checkpoint_interval}",
            ])
        sim_netlist = (
            self.config.emu_netlist_file if self.config.has_blackboxes else self.config.netlist_file
        )
        emu_framework_files = list(self.config.framework_sources)
        if self.config.extract_memories:
            for default_mem in [
                PROJECT_ROOT / "emu_framework" / "mem" / "emu_mem_sync.v",
                PROJECT_ROOT / "emu_framework" / "mem" / "emu_mem_async.v",
                PROJECT_ROOT / "emu_framework" / "mem" / "emu_mem_multi.v",
            ]:
                if default_mem.exists() and default_mem not in emu_framework_files:
                    emu_framework_files.append(default_mem)

        compile_cmd.extend([
            str(testbench),
            str(sim_netlist)
        ] + [str(p) for p in emu_framework_files])

        logger.info(f"  Netlist: {sim_netlist} ({'emu+framework' if self.config.has_blackboxes else 'gtech'})")
        logger.info(f"  Testbench: {testbench}")
        if self.config.use_two_stage:
            logger.info(
                f"  Sparse mode: tick_period={self.config.tick_period}, "
                f"checkpoint_interval={self.config.checkpoint_interval}"
            )
        result = subprocess.run(compile_cmd, capture_output=True, text=True)
        if result.returncode != 0:
            logger.error(f"gtech compilation failed: {result.stderr}")
            return False

        # 运行gtech仿真 + VPI
        logger.info("Running gtech simulation with VPI trace collector...")
        run_cmd = [
            self.config.vvp_path,
            "-M", str(vpi_path),
            "-mtrace_collector",
            str(vvp_file)
        ]

        result = subprocess.run(
            run_cmd,
            capture_output=True,
            text=True,
            cwd=str(self.config.output_dir)
        )

        # 打印VPI输出
        if result.stdout:
            for line in result.stdout.strip().split('\n'):
                if line.strip():
                    logger.info(f"  [VPI] {line}")

        if result.returncode != 0:
            logger.warning(f"gtech simulation warning: {result.stderr}")

        # 检查trace
        if not vpi_output_trace.exists():
            logger.error("Trace file not generated by VPI")
            return False

        # 显示trace文件信息
        with open(vpi_output_trace, 'r') as f:
            lines = f.readlines()
            signal_count = 0
            cycle_count = 0
            for line in lines:
                if line.startswith('$signals'):
                    signal_count = int(line.split()[1])
                if line.startswith('#'):
                    cycle_count += 1
            logger.info(f"  Trace: {vpi_output_trace}")
            logger.info(f"  Signals: {signal_count}, Ticks/Cycles: {cycle_count}")

        return True

    def step3c_state_replay(self) -> bool:
        """
        步骤3c (Stage 1): Verilator 多线程 gtech 并行状态复原
        将稀疏 Trace (每 K 个 tick 一次 Checkpoint + 每 tick 仅 PI) 展开为逐 tick 完整状态 Trace
        """
        if not self.config.use_two_stage:
            return True

        logger.info("=" * 50)
        logger.info("Step 3c (Stage 1): Verilator Multi-Threaded State Replay")
        logger.info("=" * 50)

        sys.path.insert(0, str(PROJECT_ROOT))
        from state_replay.runner import StateReplayRunner

        runner = StateReplayRunner(verilator_path=self.config.verilator_path)
        binary = runner.build_replayer(
            netlist_file=self.config.netlist_file,
            top_module=self.config.top_module,
            build_dir=self.config.replay_build_dir,
        )
        if binary is None:
            return False

        return runner.replay(
            replayer_binary=binary,
            sparse_trace=self.config.sparse_trace_file,
            full_trace=self.config.trace_file,
            clk_name=self.config.clocks,
            threads=self.config.replay_threads,
        )

    def step4_waveform_completion(self) -> bool:
        """
        步骤4: 波形补全
        使用mockturtle进行AIG仿真，补全所有组合逻辑信号
        """
        logger.info("=" * 50)
        logger.info("Step 4: Waveform Completion")
        logger.info("=" * 50)

        # 检查waveform_completion工具是否存在
        if not self.config.waveform_completion_path.exists():
            logger.error(f"waveform_completion not found: {self.config.waveform_completion_path}")
            logger.info("Please build the C++ module first:")
            logger.info(f"  cd {PROJECT_ROOT}/build && cmake .. && make")
            return False

        # 检查trace文件是否存在
        if not self.config.trace_file.exists():
            logger.error("Trace file not found. Run simulation step first.")
            return False

        # 运行波形补全 (Stage 2)
        completion_cmd = [
            str(self.config.waveform_completion_path),
            "--aig", str(self.config.aig_file),
            "--mapping", str(self.config.mapping_file),
            "--trace", str(self.config.trace_file),
            "--output", str(self.config.completed_vcd)
        ]
        if self.config.target_signals:
            completion_cmd.extend(["--signals", self.config.target_signals])

        logger.info(f"Running: {' '.join(completion_cmd)}")
        result = subprocess.run(completion_cmd, capture_output=True, text=True)

        if result.returncode != 0:
            logger.error(f"Waveform completion failed: {result.stderr}")
            return False

        if result.stdout:
            for line in result.stdout.strip().split('\n'):
                logger.info(f"  {line}")

        logger.info(f"  Completed VCD: {self.config.completed_vcd}")
        return True

    def step5_verification(self) -> bool:
        """
        步骤5: 验证
        对比golden VCD与补全VCD
        """
        logger.info("=" * 50)
        logger.info("Step 5: Verification")
        logger.info("=" * 50)

        sys.path.insert(0, str(PROJECT_ROOT))
        from orchestrator.verify import VCDComparator

        if not self.config.golden_vcd.exists():
            logger.warning("Golden VCD not found, skipping verification")
            return True

        if not self.config.completed_vcd.exists():
            logger.error("Completed VCD not found")
            return False

        comparator = VCDComparator()
        diff_count = comparator.compare(
            self.config.golden_vcd,
            self.config.completed_vcd,
            mapping_json=self.config.mapping_file if self.config.mapping_file.exists() else None,
        )

        if diff_count == 0:
            logger.info("Verification PASSED: No differences found")
            return True
        elif diff_count > 0:
            if self.config.strict_verify:
                logger.error(f"Verification FAILED: {diff_count} differences found")
                return False
            logger.warning(f"Verification: {diff_count} differences found")
            # 返回True以允许流水线继续（差异可能是预期的）
            return True
        else:
            logger.error("Verification failed")
            return False

    def steps(self):
        """(key, 名称, 函数) 列表，key用于 --stop-after"""
        step_list = [
            ("synthesis", "Synthesis", self.step1_synthesis),
            ("signals", "Generate Signal List", self.step2_generate_signal_list),
            ("rtl_sim", "RTL Simulation (Golden VCD)", self.step3a_rtl_simulation),
            ("gtech_sim", "gtech Simulation (Trace)", self.step3b_gtech_simulation),
        ]
        if self.config.use_two_stage:
            step_list.append(("replay", "Stage 1 State Replay (Verilator)", self.step3c_state_replay))
        step_list.extend([
            ("completion", "Waveform Completion", self.step4_waveform_completion),
            ("verify", "Verification", self.step5_verification),
        ])
        return step_list

    def run_all(self, stop_after: Optional[str] = None) -> bool:
        """运行完整流水线；stop_after 指定在某一步之后停止"""
        logger.info("=" * 60)
        logger.info("FullVision Demo Pipeline")
        logger.info("=" * 60)

        start_time = time.time()

        for step_key, step_name, step_func in self.steps():
            logger.info(f"\n>>> Running: {step_name}")
            if not step_func():
                logger.error(f"Pipeline failed at step: {step_name}")
                return False
            if step_key == stop_after:
                logger.info(f"Stopping after step: {step_name}")
                break

        elapsed = time.time() - start_time
        logger.info("=" * 60)
        logger.info(f"Pipeline completed successfully in {elapsed:.2f}s")
        logger.info("=" * 60)

        return True


def main():
    import argparse

    parser = argparse.ArgumentParser(description="FullVision Demo Pipeline")
    parser.add_argument("--dut", help="RTL DUT file (default: designs/picorv32_soc/picorv32_soc.v)")
    parser.add_argument("--testbench", help="Testbench file (default: designs/picorv32_soc/testbench.v)")
    parser.add_argument("--top", default="picorv32_soc", help="Top module name")
    parser.add_argument("--output-dir", help="Output directory (default: output)")
    parser.add_argument("--stop-after",
                        choices=["synthesis", "signals", "rtl_sim", "gtech_sim", "replay", "completion", "verify"],
                        help="Stop after the given step")
    parser.add_argument("--tick-period", type=int, default=0,
                        help="Independent sampling tick period in simulation time units (e.g. 5000 for 5ns); 0 uses posedge clk")
    parser.add_argument("--checkpoint-interval", type=int, default=1,
                        help="Checkpoint interval in ticks/cycles (e.g. 64 enables two-stage Verilator replay)")
    parser.add_argument("--replay-threads", type=int, default=0,
                        help="Worker threads for Stage 1 Verilator state replay (0 = auto)")
    parser.add_argument("--clocks", default="clk",
                        help="Comma-separated primary clock signal names for Stage 1 replay (default: clk)")
    parser.add_argument("--signals",
                        help="Comma-separated RTL signal names for Stage 2 on-demand completion")
    parser.add_argument("--blackbox-stub", action="append", default=[],
                        help="Yosys blackbox stub Verilog file (repeatable)")
    parser.add_argument("--framework-src", action="append", default=[],
                        help="Framework backend Verilog file for RTL/emu simulation (repeatable)")
    parser.add_argument("--extract-memories", action="store_true",
                        help="Automatically extract plain RTL memories into emu_mem_sync / emu_mem_async backends")
    parser.add_argument("--extract-mem-min-bits", type=int, default=256,
                        help="Minimum total bits for automatic RTL memory extraction (default: 256)")
    parser.add_argument("--strict", action="store_true",
                        help="Fail verification if any VCD difference is found")

    args = parser.parse_args()

    # 默认路径 (转为绝对路径: 仿真在output_dir下运行, 相对路径会错位)
    dut_file = Path(args.dut).resolve() if args.dut else PROJECT_ROOT / "designs" / "picorv32_soc" / "picorv32_soc.v"
    testbench_file = Path(args.testbench).resolve() if args.testbench else PROJECT_ROOT / "designs" / "picorv32_soc" / "testbench.v"
    output_dir = Path(args.output_dir).resolve() if args.output_dir else PROJECT_ROOT / "output"
    blackbox_stubs = [Path(p).resolve() for p in args.blackbox_stub]
    framework_sources = [Path(p).resolve() for p in args.framework_src]

    config = PipelineConfig(
        dut_file=dut_file,
        testbench_file=testbench_file,
        top_module=args.top,
        output_dir=output_dir,
        tick_period=args.tick_period,
        checkpoint_interval=args.checkpoint_interval,
        replay_threads=args.replay_threads,
        clocks=args.clocks,
        target_signals=args.signals,
        blackbox_stubs=blackbox_stubs,
        framework_sources=framework_sources,
        extract_memories=args.extract_memories,
        extract_mem_min_bits=args.extract_mem_min_bits,
        strict_verify=args.strict
    )

    pipeline = FullVisionPipeline(config)
    success = pipeline.run_all(stop_after=args.stop_after)

    return 0 if success else 1


if __name__ == "__main__":
    exit(main())
