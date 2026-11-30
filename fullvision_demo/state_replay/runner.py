#!/usr/bin/env python3
"""
Stage 1 State Replay Runner - 使用 Verilator 将 gtech 网表编成多线程状态复原器，
从 64-tick 稀疏 Trace (Checkpoint + PI) 并行复原出逐 tick 完整状态 Trace。
"""

import logging
import os
import subprocess
from pathlib import Path
from typing import Optional

logger = logging.getLogger(__name__)

REPLAY_MAIN_CPP = Path(__file__).resolve().parent / "src" / "replay_main.cpp"


class StateReplayRunner:
    """Verilator 多线程 Stage 1 状态复原封装"""

    def __init__(self, verilator_path: str = "verilator"):
        self.verilator_path = verilator_path

    def build_replayer(
        self,
        netlist_file: Path,
        top_module: str,
        build_dir: Path,
        jobs: Optional[int] = None,
    ) -> Optional[Path]:
        """用 Verilator 编译 gtech 网表 + 通用多线程重放驱动"""
        if not REPLAY_MAIN_CPP.is_file():
            logger.error(f"Replay driver source not found: {REPLAY_MAIN_CPP}")
            return None

        build_dir.mkdir(parents=True, exist_ok=True)
        jobs = jobs or os.cpu_count() or 2
        binary = build_dir / "state_replay"

        cmd = [
            self.verilator_path,
            "--cc",
            "--exe",
            "--build",
            "-j", str(jobs),
            "--public-flat-rw",
            "--Wno-MULTIDRIVEN",
            "--Wno-UNOPTFLAT",
            "--Wno-WIDTHEXPAND",
            "--Wno-WIDTHTRUNC",
            "--Wno-SYNCASYNCNET",
            "--prefix", "Vdut",
            "--top-module", top_module,
            "-Mdir", str(build_dir),
            "-o", str(binary),
            "-CFLAGS", "-O2 -std=c++17",
            "-LDFLAGS", "-pthread",
            str(netlist_file.resolve()),
            str(REPLAY_MAIN_CPP),
        ]

        logger.info(f"Building Verilator Stage 1 replayer for {top_module}...")
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            logger.error(f"Verilator replay build failed:\n{res.stdout}\n{res.stderr}")
            return None

        if not binary.is_file():
            logger.error(f"Replayer binary not produced: {binary}")
            return None

        logger.info(f"  Built replayer: {binary}")
        return binary

    def replay(
        self,
        replayer_binary: Path,
        sparse_trace: Path,
        full_trace: Path,
        clk_name: str = "clk",
        threads: int = 0,
    ) -> bool:
        """运行多线程 Stage 1 窗口状态复原"""
        cmd = [
            str(replayer_binary),
            "--input", str(sparse_trace),
            "--output", str(full_trace),
            "--clk", clk_name,
        ]
        if threads > 0:
            cmd.extend(["--threads", str(threads)])

        logger.info(f"Running Stage 1 state replay: {' '.join(cmd)}")
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.stdout:
            for line in res.stdout.strip().splitlines():
                logger.info(f"  [Replay] {line}")
        if res.returncode != 0:
            logger.error(f"Stage 1 state replay failed:\n{res.stderr}")
            return False

        return full_trace.is_file()
