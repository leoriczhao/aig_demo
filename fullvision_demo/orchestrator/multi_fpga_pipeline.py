#!/usr/bin/env python3
"""
FullVision Multi-FPGA Scheme B End-to-End Pipeline

Stages:
  1. Yosys 3-stage compile:
     (a) Elab: `emit_elab_module_aigs` -> per-instance <hier>.aag + signal_map.json + fv_reg_id
     (b) Regular Synthesis: `flatten; opt_expr; opt_merge; opt_clean` (DFFs kept via fv_reg_id)
     (c) Gate-Level Partition: `partition_split` -> synth_emu.v, fpga_k_gtech.v, cut_table.json,
         fpga_k_meta.json, reg_placement_map.json
  2. Parallel Verilator build of `replay_fpga_0..N-1`
  3a. Original RTL simulation (iverilog) -> golden.vcd
  3b. Global `synth_emu.v` simulation (iverilog + VPI) -> raw_sparse.trace
  4. Trace Splitter -> sparse_fpga_0..N-1.trace + global_pi_bb_win_0..M-1.fvpi
     (supports both `post_settle` and `pre_edge` Shadow FF -1 tick alignment)
  5. Stage 1 parallel per-FPGA state replay -> state_fpga_k_win_m.fvstate
  6. Stage 2 hierarchical module-AIG completion (64-bit word-parallel + Tarjan SCC +
     window-parallel VCD emission + ordered merge) -> merged.vcd
  7. Strict Golden VCD vs merged.vcd verification (0 mismatch)
"""

import argparse
import bisect
import concurrent.futures
import json
import logging
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import List, Optional, Tuple

logging.basicConfig(
    level=logging.INFO,
    format="%(asctime)s - %(levelname)s - %(message)s",
)
logger = logging.getLogger(__name__)

PROJECT_ROOT = Path(__file__).resolve().parent.parent
PLUGIN_SO = PROJECT_ROOT / "compiler" / "yosys_plugin" / "signal_mapper.so"
MULTI_FPGA_COMPLETION_BIN = PROJECT_ROOT / "build" / "multi_fpga_completion"

sys.path.insert(0, str(PROJECT_ROOT))
from orchestrator.trace_splitter import split_trace, synthesize_pre_edge_trace
from orchestrator.verify import VCDParser
from state_replay.runner import StateReplayRunner


@dataclass
class MultiFpgaConfig:
    dut_file: Path
    testbench_file: Path
    top_module: str
    output_dir: Path
    num_fpgas: int = 2
    partition_spec: Optional[Path] = None
    replicate_clocks: bool = False
    cut_sample_phase: str = "post_settle"  # post_settle | pre_edge
    tick_period: int = 5000
    checkpoint_interval: int = 32
    clocks: str = "clk"
    replay_threads: int = 0
    stage2_threads: int = 0
    extract_memories: bool = False
    extract_mem_min_bits: int = 256
    blackbox_stubs: List[Path] = field(default_factory=list)
    framework_sources: List[Path] = field(default_factory=list)
    filter_modules: Optional[str] = None
    filter_signals: Optional[str] = None
    yosys_path: str = "yosys"
    iverilog_path: str = "iverilog"
    vvp_path: str = "vvp"
    verilator_path: str = "verilator"


class MultiFpgaPipeline:
    def __init__(self, cfg: MultiFpgaConfig):
        self.cfg = cfg
        self.elab_dir = cfg.output_dir / "elab"
        self.part_dir = cfg.output_dir / "partition"
        self.traces_dir = cfg.output_dir / "traces"
        self.fvstate_dir = cfg.output_dir / "fvstate"
        self.replay_dir = cfg.output_dir / "replay_build"
        self.vcd_dir = cfg.output_dir / "vcd"

        for d in [self.elab_dir, self.part_dir, self.traces_dir,
                  self.fvstate_dir, self.replay_dir, self.vcd_dir]:
            d.mkdir(parents=True, exist_ok=True)

    @property
    def signal_map_json(self) -> Path:
        return self.elab_dir / "signal_map.json"

    @property
    def synth_emu_v(self) -> Path:
        return self.part_dir / "synth_emu.v"

    @property
    def cut_table_json(self) -> Path:
        return self.part_dir / "cut_table.json"

    @property
    def reg_map_json(self) -> Path:
        return self.part_dir / "reg_placement_map.json"

    @property
    def raw_signal_list(self) -> Path:
        return self.part_dir / "vpi_signals.txt"

    @property
    def raw_sparse_trace(self) -> Path:
        return self.traces_dir / "raw_sparse.trace"

    @property
    def golden_vcd(self) -> Path:
        return self.vcd_dir / f"{self.cfg.top_module}_golden.vcd"

    @property
    def merged_vcd(self) -> Path:
        return self.vcd_dir / f"{self.cfg.top_module}_merged.vcd"

    def fpga_meta_path(self, k: int) -> Path:
        return self.part_dir / f"fpga_{k}_meta.json"

    def fpga_gtech_path(self, k: int) -> Path:
        return self.part_dir / f"fpga_{k}_gtech.v"

    def step1_compile_and_partition(self) -> bool:
        logger.info("=" * 60)
        logger.info("Step 1: Elab Module AIGs -> Regular Synthesis -> Gate-Level Partition")
        logger.info("=" * 60)

        if not PLUGIN_SO.is_file():
            logger.error(f"Yosys plugin not found: {PLUGIN_SO}")
            return False

        lines = []
        for bb in self.cfg.blackbox_stubs:
            lines.append(f"read_verilog {bb.resolve()}")
        lines.append(f"read_verilog -I{self.cfg.dut_file.parent.resolve()} {self.cfg.dut_file.resolve()}")
        lines.append(f"hierarchy -top {self.cfg.top_module}")
        lines.append("proc")
        if self.cfg.extract_memories:
            lines.extend([
                "memory_dff",
                "opt_clean",
                f"extract_memories -min_bits {self.cfg.extract_mem_min_bits}",
                "memory_map",
            ])
        lines.extend([
            "techmap",
            "dfflegalize -cell $_DFF_P_ 01 -cell $_DFF_N_ 01 -cell $_DFF_PP0_ 01 -cell $_DFF_PP1_ 01 -cell $_DFF_PN0_ 01 -cell $_DFF_PN1_ 01 -cell $_DFF_NP0_ 01 -cell $_DFF_NP1_ 01 -cell $_DFF_NN0_ 01 -cell $_DFF_NN1_ 01",
            # --- Stage 1A: Freeze Elab per-module AIGs & tag DFFs with fv_reg_id BEFORE synthesis opt ---
            f"emit_elab_module_aigs {self.elab_dir.resolve()}",
            # --- Stage 1B: Regular synthesis (full comb opt; DFFs kept via fv_reg_id + keep) ---
            "flatten",
            "opt_expr",
            "opt_merge",
            "opt_clean",
        ])

        part_cmd = (
            f"partition_split -num_fpgas {self.cfg.num_fpgas} "
            f"-out_dir {self.part_dir.resolve()}"
        )
        if self.cfg.partition_spec is not None:
            part_cmd += f" -spec {self.cfg.partition_spec.resolve()}"
        if self.cfg.replicate_clocks:
            part_cmd += " -replicate_clocks"
        lines.append(part_cmd)

        script = "\n".join(lines) + "\n"
        with tempfile.NamedTemporaryFile(mode="w", suffix=".ys", delete=False) as tf:
            tf.write(script)
            ys_path = Path(tf.name)

        try:
            res = subprocess.run(
                [self.cfg.yosys_path, "-m", str(PLUGIN_SO), "-s", str(ys_path)],
                capture_output=True,
                text=True,
            )
            if res.returncode != 0:
                logger.error(f"Yosys failed:\n{res.stdout}\n{res.stderr}")
                return False
            for line in res.stdout.splitlines():
                if any(k in line for k in [
                    "Elab AIG", "Emitted ", "Loaded partition spec", "Clock-cone replication",
                    "Wrote global emu", "FPGA ", "Wrote reg_placement_map", "Warning:"
                ]):
                    logger.info(f"  [Yosys] {line.strip()}")
        finally:
            ys_path.unlink(missing_ok=True)

        return (
            self.signal_map_json.is_file()
            and self.synth_emu_v.is_file()
            and self.cut_table_json.is_file()
            and self.reg_map_json.is_file()
        )

    def step2_build_replayers(self) -> Optional[List[Path]]:
        logger.info("=" * 60)
        logger.info(f"Step 2: Parallel Verilator Build ({self.cfg.num_fpgas} FPGA shards)")
        logger.info("=" * 60)

        runner = StateReplayRunner(verilator_path=self.cfg.verilator_path)

        def build_one(k: int) -> Optional[Path]:
            meta = json.loads(self.fpga_meta_path(k).read_text())
            return runner.build_replayer(
                netlist_file=self.fpga_gtech_path(k).resolve(),
                top_module=meta["module_name"],
                build_dir=(self.replay_dir / f"fpga_{k}").resolve(),
            )

        binaries: List[Optional[Path]] = [None] * self.cfg.num_fpgas
        with concurrent.futures.ThreadPoolExecutor(max_workers=self.cfg.num_fpgas) as ex:
            futs = {ex.submit(build_one, k): k for k in range(self.cfg.num_fpgas)}
            for fut in concurrent.futures.as_completed(futs):
                k = futs[fut]
                binaries[k] = fut.result()

        if any(b is None for b in binaries):
            logger.error("One or more FPGA Stage 1 Verilator builds failed")
            return None
        return [b for b in binaries if b is not None]

    def _generate_vpi_signal_list(self) -> None:
        cut_table = json.loads(self.cut_table_json.read_text())
        entries = []

        # Global top PIs (every tick)
        for pi in cut_table.get("top_pis", []):
            entries.append((f"testbench.dut.{pi['name']}", int(pi["width"]), "input"))
        # Blackbox output probes (every tick)
        for bb in cut_table.get("bb_outputs", []):
            entries.append((f"testbench.dut.{bb['probe_wire']}", int(bb["width"]), "input"))
        # Canonical deduplicated cross-FPGA cut probes (every tick)
        for c in cut_table.get("cuts", []):
            entries.append((f"testbench.dut.{c['probe_wire']}", 1, "input"))
        # All local DFF probes across all FPGAs (checkpoint ticks only!)
        for k in range(self.cfg.num_fpgas):
            meta = json.loads(self.fpga_meta_path(k).read_text())
            for dff in meta.get("local_dffs", []):
                entries.append((f"testbench.dut.{dff['name']}", int(dff.get("width", 1)), "latch"))

        with open(self.raw_signal_list, "w") as f:
            for name, width, kind in entries:
                f.write(f"{name} {width} {kind}\n")

        n_in = sum(1 for _, _, k in entries if k == "input")
        n_dff = sum(1 for _, _, k in entries if k == "latch")
        logger.info(
            f"  VPI signal list: {len(entries)} signals "
            f"(every-tick PI/BB/Cut={n_in}, checkpoint-only DFF={n_dff})"
        )

    def step3_simulate_golden_and_vpi(self) -> bool:
        logger.info("=" * 60)
        logger.info("Step 3: Golden RTL Simulation + Global synth_emu VPI Trace Capture")
        logger.info("=" * 60)

        self._generate_vpi_signal_list()

        # 3a. Golden RTL simulation
        vvp_rtl = self.cfg.output_dir / "sim_rtl.vvp"
        rtl_cmd = [
            self.cfg.iverilog_path, "-o", str(vvp_rtl), "-g2012",
            "-I", str(self.cfg.dut_file.parent.resolve()),
            f'-DGOLDEN_VCD_FILE="{self.golden_vcd.resolve()}"',
            "-DGOLDEN_VCD",
            str(self.cfg.testbench_file.resolve()),
            str(self.cfg.dut_file.resolve()),
        ] + [str(p.resolve()) for p in self.cfg.framework_sources]

        res = subprocess.run(rtl_cmd, capture_output=True, text=True)
        if res.returncode != 0:
            logger.error(f"Golden RTL compile failed:\n{res.stderr}")
            return False
        res = subprocess.run([self.cfg.vvp_path, str(vvp_rtl)], capture_output=True, text=True)
        if res.returncode != 0 or not self.golden_vcd.is_file():
            logger.error(f"Golden RTL sim failed:\n{res.stderr}")
            return False
        logger.info(f"  Golden VCD: {self.golden_vcd}")

        # 3b. Global synth_emu + VPI sparse trace capture
        vpi_dir = PROJECT_ROOT / "runtime" / "vpi"
        if not (vpi_dir / "trace_collector.vpi").is_file():
            logger.error(f"VPI plugin missing: {vpi_dir / 'trace_collector.vpi'}")
            return False

        vvp_emu = self.cfg.output_dir / "sim_emu.vvp"
        emu_cmd = [
            self.cfg.iverilog_path, "-o", str(vvp_emu), "-g2012",
            f'-DTRACE_SIGNAL_LIST="{self.raw_signal_list.resolve()}"',
            f'-DTRACE_OUTPUT_FILE="{self.raw_sparse_trace.resolve()}"',
            f"-DTRACE_TICK_PERIOD={self.cfg.tick_period}",
            f"-DTRACE_CHECKPOINT_INTERVAL={self.cfg.checkpoint_interval}",
            str(self.cfg.testbench_file.resolve()),
            str(self.synth_emu_v.resolve()),
        ] + [str(p.resolve()) for p in self.cfg.framework_sources]

        res = subprocess.run(emu_cmd, capture_output=True, text=True)
        if res.returncode != 0:
            logger.error(f"synth_emu compile failed:\n{res.stderr}")
            return False

        res = subprocess.run(
            [self.cfg.vvp_path, "-M", str(vpi_dir), "-mtrace_collector", str(vvp_emu)],
            capture_output=True,
            text=True,
            cwd=str(self.cfg.output_dir),
        )
        if res.returncode != 0 or not self.raw_sparse_trace.is_file():
            logger.error(f"synth_emu VPI sim failed:\n{res.stdout}\n{res.stderr}")
            return False
        logger.info(f"  Raw sparse trace: {self.raw_sparse_trace}")
        return True

    def step4_split_traces(self) -> Tuple[int, int]:
        logger.info("=" * 60)
        logger.info(f"Step 4: Trace Splitting (phase={self.cfg.cut_sample_phase})")
        logger.info("=" * 60)

        input_trace = self.raw_sparse_trace
        if self.cfg.cut_sample_phase == "pre_edge":
            pre_edge_trace = self.traces_dir / "raw_pre_edge.trace"
            synthesize_pre_edge_trace(self.raw_sparse_trace, self.cut_table_json, pre_edge_trace)
            input_trace = pre_edge_trace
            logger.info(f"  Synthesized Pre-Edge Shadow FF hardware trace: {pre_edge_trace}")

        meta_files = [self.fpga_meta_path(k) for k in range(self.cfg.num_fpgas)]
        num_windows, num_frames = split_trace(
            raw_sparse_trace=input_trace,
            cut_table_json=self.cut_table_json,
            fpga_meta_files=meta_files,
            out_sparse_dir=self.traces_dir,
            out_fvstate_dir=self.fvstate_dir,
            cut_sample_phase=self.cfg.cut_sample_phase,
        )
        logger.info(f"  Split complete: {num_windows} checkpoint window(s), {num_frames} total ticks")
        return num_windows, num_frames

    def step5_stage1_parallel_replay(self, binaries: List[Path]) -> bool:
        logger.info("=" * 60)
        logger.info(f"Step 5 (Stage 1): Parallel Per-FPGA State Replay ({self.cfg.num_fpgas} FPGAs)")
        logger.info("=" * 60)

        def run_one(k: int) -> bool:
            meta = json.loads(self.fpga_meta_path(k).read_text())
            clock_cuts = ",".join(meta.get("clock_cuts", []))
            cmd = [
                str(binaries[k]),
                "--input", str(self.traces_dir / f"sparse_fpga_{k}.trace"),
                "--fvstate-dir", str(self.fvstate_dir),
                "--fpga-id", str(k),
                "--clk", self.cfg.clocks,
            ]
            if clock_cuts:
                cmd.extend(["--clock-cuts", clock_cuts])
            if self.cfg.replay_threads > 0:
                cmd.extend(["--threads", str(self.cfg.replay_threads)])

            res = subprocess.run(cmd, capture_output=True, text=True)
            for line in res.stdout.strip().splitlines():
                logger.info(f"  [FPGA {k}] {line}")
            if res.returncode != 0:
                logger.error(f"Stage 1 replay failed for FPGA {k}:\n{res.stderr}")
                return False
            return True

        with concurrent.futures.ThreadPoolExecutor(max_workers=self.cfg.num_fpgas) as ex:
            results = list(ex.map(run_one, range(self.cfg.num_fpgas)))
        return all(results)

    def step6_stage2_module_completion(self, num_windows: int) -> bool:
        logger.info("=" * 60)
        logger.info("Step 6 (Stage 2): Hierarchical Module-AIG Word-Parallel Completion")
        logger.info("=" * 60)

        if not MULTI_FPGA_COMPLETION_BIN.is_file():
            logger.error(f"multi_fpga_completion binary missing: {MULTI_FPGA_COMPLETION_BIN}")
            return False

        cmd = [
            str(MULTI_FPGA_COMPLETION_BIN),
            "--signal-map", str(self.signal_map_json),
            "--reg-map", str(self.reg_map_json),
            "--fvstate-dir", str(self.fvstate_dir),
            "--num-fpgas", str(self.cfg.num_fpgas),
            "--num-windows", str(num_windows),
            "--output", str(self.merged_vcd),
            "--scope", "dut",
        ]
        if self.cfg.filter_modules:
            cmd.extend(["--modules", self.cfg.filter_modules])
        if self.cfg.filter_signals:
            cmd.extend(["--signals", self.cfg.filter_signals])
        if self.cfg.stage2_threads > 0:
            cmd.extend(["--threads", str(self.cfg.stage2_threads)])

        res = subprocess.run(cmd, capture_output=True, text=True)
        for line in res.stdout.strip().splitlines():
            logger.info(f"  [Stage2] {line}")
        if res.returncode != 0:
            logger.error(f"Stage 2 completion failed:\n{res.stderr}")
            return False
        return self.merged_vcd.is_file()

    def step7_verify_golden(self) -> bool:
        logger.info("=" * 60)
        logger.info("Step 7: Strict Golden VCD vs Merged VCD Verification")
        logger.info("=" * 60)

        golden = VCDParser(self.golden_vcd)
        merged = VCDParser(self.merged_vcd)
        if not golden.parse() or not merged.parse():
            logger.error("Failed to parse VCD files")
            return False

        def build_timeline(vcd: VCDParser):
            tl = {}
            for t in sorted(vcd.values.keys()):
                for sid, val in vcd.values[t].items():
                    pair = tl.get(sid)
                    if pair is None:
                        tl[sid] = ([t], [val])
                    else:
                        pair[0].append(t)
                        pair[1].append(val)
            return tl

        def lookup(tl, sid: str, t: int):
            pair = tl.get(sid)
            if pair is None:
                return None
            ts, vs = pair
            idx = bisect.bisect_right(ts, t) - 1
            return vs[idx] if idx >= 0 else None

        golden_tl = build_timeline(golden)
        merged_tl = build_timeline(merged)

        golden_names = set(golden.name_to_id.keys())
        merged_names = sorted(set(merged.name_to_id.keys()))
        common = [s for s in merged_names if s in golden_names]

        if not common:
            logger.error("No overlapping signals between Golden VCD and Merged VCD!")
            return False

        timestamps = sorted(merged.values.keys())
        mismatches = []
        checks = 0
        x_skipped = 0
        for sig in common:
            gsid = golden.name_to_id[sig]
            msid = merged.name_to_id[sig]
            for t in timestamps:
                gv = lookup(golden_tl, gsid, t)
                mv = lookup(merged_tl, msid, t)
                if gv is None or mv is None:
                    mismatches.append((t, sig, gv, mv))
                    continue
                gl = gv.lower()
                if "x" in gl or "z" in gl:
                    x_skipped += 1
                    continue
                checks += 1
                if (gl.lstrip("0") or "0") != (mv.lower().lstrip("0") or "0"):
                    mismatches.append((t, sig, gv, mv))

        logger.info(
            f"  Verified {len(common)} hierarchical RTL signals x {len(timestamps)} ticks = "
            f"{checks} known 2-state checks ({x_skipped} golden x/z skipped), {len(mismatches)} mismatches"
        )
        for m in mismatches[:15]:
            logger.error(f"    MISMATCH t={m[0]} {m[1]}: golden={m[2]} merged={m[3]}")

        return len(mismatches) == 0

    def run(self) -> bool:
        t0 = time.time()
        if not self.step1_compile_and_partition():
            return False
        binaries = self.step2_build_replayers()
        if binaries is None:
            return False
        if not self.step3_simulate_golden_and_vpi():
            return False
        num_windows, _ = self.step4_split_traces()
        if not self.step5_stage1_parallel_replay(binaries):
            return False
        if not self.step6_stage2_module_completion(num_windows):
            return False
        ok = self.step7_verify_golden()
        elapsed = time.time() - t0
        logger.info("=" * 60)
        logger.info(f"Multi-FPGA Pipeline {'PASSED' if ok else 'FAILED'} in {elapsed:.2f}s")
        logger.info("=" * 60)
        return ok


def main():
    parser = argparse.ArgumentParser(description="FullVision Multi-FPGA Scheme B Pipeline")
    parser.add_argument("--dut", required=True, help="RTL source file")
    parser.add_argument("--testbench", required=True, help="Testbench file")
    parser.add_argument("--top", required=True, help="Top module name")
    parser.add_argument("--output-dir", required=True, help="Output directory")
    parser.add_argument("--num-fpgas", type=int, default=2, help="Number of FPGAs")
    parser.add_argument("--partition-spec", help="Optional partition spec file")
    parser.add_argument("--replicate-clocks", action="store_true", help="Replicate combinational clock cones")
    parser.add_argument("--cut-sample-phase", choices=["post_settle", "pre_edge"], default="post_settle")
    parser.add_argument("--tick-period", type=int, default=5000)
    parser.add_argument("--checkpoint-interval", type=int, default=32)
    parser.add_argument("--clocks", default="clk")
    parser.add_argument("--extract-memories", action="store_true")
    parser.add_argument("--extract-mem-min-bits", type=int, default=256)
    parser.add_argument("--blackbox-stub", action="append", default=[])
    parser.add_argument("--framework-src", action="append", default=[])
    parser.add_argument("--modules", help="Optional Stage 2 module filter (CSV)")
    parser.add_argument("--signals", help="Optional Stage 2 signal filter (CSV)")
    parser.add_argument("--threads", type=int, default=0)
    args = parser.parse_args()

    cfg = MultiFpgaConfig(
        dut_file=Path(args.dut).resolve(),
        testbench_file=Path(args.testbench).resolve(),
        top_module=args.top,
        output_dir=Path(args.output_dir).resolve(),
        num_fpgas=args.num_fpgas,
        partition_spec=Path(args.partition_spec) if args.partition_spec else None,
        replicate_clocks=args.replicate_clocks,
        cut_sample_phase=args.cut_sample_phase,
        tick_period=args.tick_period,
        checkpoint_interval=args.checkpoint_interval,
        clocks=args.clocks,
        extract_memories=args.extract_memories,
        extract_mem_min_bits=args.extract_mem_min_bits,
        blackbox_stubs=[Path(p) for p in args.blackbox_stub],
        framework_sources=[Path(p) for p in args.framework_src],
        filter_modules=args.modules,
        filter_signals=args.signals,
        replay_threads=args.threads,
        stage2_threads=args.threads,
    )

    pipe = MultiFpgaPipeline(cfg)
    sys.exit(0 if pipe.run() else 1)


if __name__ == "__main__":
    main()
