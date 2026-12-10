#!/usr/bin/env python3
"""
FullVision Multi-FPGA Trace Splitter (M4)

Unpacks a global sparse trace (captured by VPI or Emulator hardware) into:
  1. N per-FPGA sparse traces `sparse_fpga_<k>.trace` for Stage 1 Verilator replay
     (remapping canonical cut probes `__fv_cut_out_<id>` -> `__fv_cut_in_<id>`,
      blackbox probes `__fv_bb_probe_*` -> `__fv_bb_*`, and optional pre_edge -1 tick alignment)
  2. M per-window compact 64-tick block-transposed `.fvpi` binary files
     `global_pi_bb_win_<m>.fvpi` for Stage 2 Elab module AIG completion
"""

import json
import struct
from pathlib import Path
from typing import Dict, List, Tuple


FVST_MAGIC = b"FVST"
FVST_VERSION = 1
GLOBAL_PI_FPGA_ID = 0xFFFFFFFF


def _strip_prefix(full_name: str, dut_prefix: str) -> str:
    if dut_prefix and full_name.startswith(dut_prefix):
        return full_name[len(dut_prefix):]
    dot = full_name.rfind(".")
    return full_name[dot + 1:] if dot >= 0 else full_name


def _detect_dut_prefix(signal_names: List[str]) -> str:
    min_dots = None
    best_prefix = ""
    for name in signal_names:
        dots = name.count(".")
        if dots == 0:
            return ""
        if min_dots is None or dots < min_dots:
            min_dots = dots
            best_prefix = name[: name.rfind(".") + 1]
    if best_prefix and all(n.startswith(best_prefix) for n in signal_names):
        return best_prefix
    return ""


def _parse_raw_sparse_trace(trace_path: Path):
    tick_period = 0
    checkpoint_interval = 1
    signals: List[Tuple[str, int, str]] = []  # (full_name, width, kind)
    frames: List[Tuple[int, bool, Dict[str, str]]] = []  # (timestamp, is_ckpt, {short_name: bin_str})

    in_signals = False
    raw_frames: List[Tuple[int, bool, Dict[str, str]]] = []
    cur_ts = 0
    cur_ckpt = True
    cur_vals: Dict[str, str] = {}
    has_frame = False

    with open(trace_path, "r") as f:
        for raw_line in f:
            line = raw_line.strip()
            if not line:
                continue
            if line.startswith("$tick_period"):
                parts = line.split()
                if len(parts) >= 2:
                    tick_period = int(parts[1])
                continue
            if line.startswith("$checkpoint_interval"):
                parts = line.split()
                if len(parts) >= 2:
                    checkpoint_interval = int(parts[1])
                continue
            if line.startswith("$signals"):
                in_signals = True
                continue
            if line == "$end":
                in_signals = False
                continue
            if line.startswith("$"):
                continue

            if in_signals:
                parts = line.split()
                if len(parts) >= 2:
                    kind = parts[2] if len(parts) >= 3 else "input"
                    signals.append((parts[0], int(parts[1]), kind))
                continue

            if line.startswith("#"):
                if has_frame:
                    raw_frames.append((cur_ts, cur_ckpt, cur_vals))
                parts = line[1:].split()
                cur_ts = int(parts[0])
                marker = parts[1] if len(parts) >= 2 else ""
                cur_ckpt = (marker == "@checkpoint") or (marker == "")
                cur_vals = {}
                has_frame = True
                continue

            if has_frame:
                parts = line.split()
                if len(parts) >= 2:
                    cur_vals[parts[0]] = parts[1]

    if has_frame:
        raw_frames.append((cur_ts, cur_ckpt, cur_vals))

    dut_prefix = _detect_dut_prefix([s[0] for s in signals])
    for ts, is_ckpt, vals in raw_frames:
        short_vals = {_strip_prefix(k, dut_prefix): v for k, v in vals.items()}
        frames.append((ts, is_ckpt, short_vals))

    return tick_period, checkpoint_interval, dut_prefix, frames


def _bit_from_bin_str(bin_str: str, bit_idx: int) -> int:
    if not bin_str or bit_idx < 0 or bit_idx >= len(bin_str):
        return 0
    return 1 if bin_str[len(bin_str) - 1 - bit_idx] == "1" else 0


def _write_fvpi_window(
    out_path: Path,
    window_id: int,
    sig_entries: List[Tuple[str, int, str]],  # (fvpi_name, width, raw_short_name)
    win_frames: List[Tuple[int, bool, Dict[str, str]]],
) -> None:
    num_frames = len(win_frames)
    num_sigs = len(sig_entries)

    bit_offsets: List[int] = []
    num_bits = 0
    for _, width, _ in sig_entries:
        bit_offsets.append(num_bits)
        num_bits += max(1, width)

    num_blocks = (num_frames + 63) // 64
    words = [0] * (num_blocks * num_bits)

    for f_idx, (_, _, vals) in enumerate(win_frames):
        blk = f_idx // 64
        lane_mask = 1 << (f_idx % 64)
        blk_base = blk * num_bits
        for s_idx, (_, width, raw_name) in enumerate(sig_entries):
            bstr = vals.get(raw_name)
            if not bstr:
                continue
            off = bit_offsets[s_idx]
            w = max(1, width)
            for b in range(w):
                if _bit_from_bin_str(bstr, b):
                    words[blk_base + off + b] |= lane_mask

    with open(out_path, "wb") as out:
        out.write(FVST_MAGIC)
        out.write(struct.pack(
            "<IIIIII",
            FVST_VERSION,
            GLOBAL_PI_FPGA_ID,
            window_id,
            num_frames,
            num_bits,
            num_sigs,
        ))
        for s_idx, (fvpi_name, width, _) in enumerate(sig_entries):
            nb = fvpi_name.encode("utf-8")
            out.write(struct.pack("<I", len(nb)))
            out.write(nb)
            out.write(struct.pack("<II", max(1, width), bit_offsets[s_idx]))

        for ts, _, _ in win_frames:
            out.write(struct.pack("<Q", ts))

        if words:
            out.write(struct.pack(f"<{len(words)}Q", *words))


def split_trace(
    raw_sparse_trace: Path,
    cut_table_json: Path,
    fpga_meta_files: List[Path],
    out_sparse_dir: Path,
    out_fvstate_dir: Path,
    cut_sample_phase: str = "post_settle",
) -> Tuple[int, int]:
    """
    Split global sparse trace into per-FPGA sparse traces and per-window .fvpi files.

    Args:
        raw_sparse_trace: Global sparse trace from VPI / hardware
        cut_table_json:   cut_table.json produced by partition_split
        fpga_meta_files:  Ordered list of fpga_0..N-1_meta.json
        out_sparse_dir:   Output directory for sparse_fpga_k.trace
        out_fvstate_dir:  Output directory for global_pi_bb_win_m.fvpi
        cut_sample_phase: "post_settle" (0-tick offset) or "pre_edge" (-1 tick shift for cuts)

    Returns:
        (num_windows, num_aligned_frames)
    """
    out_sparse_dir.mkdir(parents=True, exist_ok=True)
    out_fvstate_dir.mkdir(parents=True, exist_ok=True)

    cut_table = json.loads(cut_table_json.read_text())
    fpga_metas = [json.loads(p.read_text()) for p in fpga_meta_files]

    tick_period, checkpoint_interval, dut_prefix, frames = _parse_raw_sparse_trace(raw_sparse_trace)
    if not frames:
        raise ValueError(f"Empty raw sparse trace: {raw_sparse_trace}")

    # Map pseudo names -> raw probe wire names in synth_emu.v
    cut_pseudo_to_probe: Dict[str, str] = {}
    cut_probe_set = set()
    for c in cut_table.get("cuts", []):
        cut_pseudo_to_probe[c["pseudo_pi"]] = c["probe_wire"]
        cut_probe_set.add(c["probe_wire"])

    bb_pseudo_to_probe: Dict[str, str] = {}
    for bb in cut_table.get("bb_outputs", []):
        bb_pseudo_to_probe[bb["pseudo_name"]] = bb["probe_wire"]

    # Optional Pre-Edge Shadow FF alignment (-1 tick shift on cut probes)
    if cut_sample_phase == "pre_edge":
        if len(frames) < 2:
            raise ValueError("pre_edge alignment requires at least 2 frames (incl. trailing settle sample)")
        aligned_frames = []
        for f in range(len(frames) - 1):
            ts, is_ckpt, vals = frames[f]
            next_vals = frames[f + 1][2]
            new_vals = dict(vals)
            for probe in cut_probe_set:
                if probe in next_vals:
                    new_vals[probe] = next_vals[probe]
            aligned_frames.append((ts, is_ckpt, new_vals))
        frames = aligned_frames
    elif cut_sample_phase != "post_settle":
        raise ValueError(f"Unsupported cut_sample_phase: {cut_sample_phase}")

    # Slice into Checkpoint windows (identical rule to replay_main.cpp!)
    windows: List[Tuple[int, int]] = []
    for i, (_, is_ckpt, _) in enumerate(frames):
        if i == 0 or is_ckpt:
            if windows:
                windows[-1] = (windows[-1][0], i)
            windows.append((i, len(frames)))

    # 1. Emit per-FPGA sparse_fpga_<k>.trace
    prefix = dut_prefix if dut_prefix else "dut."
    for meta in fpga_metas:
        k = int(meta["fpga_id"])
        sig_decls: List[Tuple[str, int, str, str]] = []  # (trace_short, width, kind, raw_short)
        for pi in meta.get("top_pis", []):
            sig_decls.append((pi["name"], int(pi["width"]), "input", pi["name"]))
        for bb in meta.get("bb_pis", []):
            raw_name = bb_pseudo_to_probe.get(bb["name"], bb["name"])
            sig_decls.append((bb["name"], int(bb["width"]), "input", raw_name))
        for cut_pi in meta.get("cut_ins", []):
            raw_name = cut_pseudo_to_probe.get(cut_pi, cut_pi)
            sig_decls.append((cut_pi, 1, "input", raw_name))
        for dff in meta.get("local_dffs", []):
            sig_decls.append((dff["name"], int(dff.get("width", 1)), "latch", dff["name"]))

        out_trace = out_sparse_dir / f"sparse_fpga_{k}.trace"
        with open(out_trace, "w") as out:
            if tick_period > 0:
                out.write(f"$tick_period {tick_period}\n")
            if checkpoint_interval > 1:
                out.write(f"$checkpoint_interval {checkpoint_interval}\n")
            out.write(f"$signals {len(sig_decls)}\n")
            for trace_short, width, kind, _ in sig_decls:
                out.write(f"{prefix}{trace_short} {width} {kind}\n")
            out.write("$end\n")

            for ts, is_ckpt, vals in frames:
                marker = "@checkpoint" if is_ckpt else "@pi"
                out.write(f"#{ts} {marker}\n")
                for trace_short, _, kind, raw_short in sig_decls:
                    if not is_ckpt and kind == "latch":
                        continue
                    v = vals.get(raw_short)
                    if v is not None:
                        out.write(f"{prefix}{trace_short} {v}\n")

    # 2. Emit per-window global_pi_bb_win_<m>.fvpi for Stage 2
    fvpi_entries: List[Tuple[str, int, str]] = []  # (fvpi_name, width, raw_short)
    for pi in cut_table.get("top_pis", []):
        fvpi_entries.append((f"top_pi:{pi['name']}", int(pi["width"]), pi["name"]))
    for bb in cut_table.get("bb_outputs", []):
        fvpi_entries.append((f"bb:{bb['probe_path']}", int(bb["width"]), bb["probe_wire"]))

    for w_idx, (start_i, end_i) in enumerate(windows):
        fvpi_path = out_fvstate_dir / f"global_pi_bb_win_{w_idx}.fvpi"
        _write_fvpi_window(fvpi_path, w_idx, fvpi_entries, frames[start_i:end_i])

    return len(windows), len(frames)


def synthesize_pre_edge_trace(post_settle_trace: Path, cut_table_json: Path, out_pre_edge_trace: Path) -> None:
    """
    Helper for M2 verification: converts a post_settle VPI trace into a realistic
    pre_edge Shadow FF hardware trace (where cut probes at frame f hold frame f-1's
    settled value, plus 1 trailing settle frame at the end).
    """
    cut_table = json.loads(cut_table_json.read_text())
    cut_probes = {c["probe_wire"] for c in cut_table.get("cuts", [])}

    tick_period, checkpoint_interval, dut_prefix, frames = _parse_raw_sparse_trace(post_settle_trace)
    prefix = dut_prefix if dut_prefix else "dut."

    # Read original header lines directly
    header_lines: List[str] = []
    with open(post_settle_trace, "r") as f:
        for line in f:
            header_lines.append(line)
            if line.strip() == "$end":
                break

    with open(out_pre_edge_trace, "w") as out:
        for line in header_lines:
            out.write(line)
        for i, (ts, is_ckpt, vals) in enumerate(frames):
            marker = "@checkpoint" if is_ckpt else "@pi"
            out.write(f"#{ts} {marker}\n")
            prev_vals = frames[i - 1][2] if i > 0 else {}
            for k, v in vals.items():
                if k in cut_probes:
                    shifted_v = prev_vals.get(k, "0" * len(v))
                    out.write(f"{prefix}{k} {shifted_v}\n")
                else:
                    out.write(f"{prefix}{k} {v}\n")
        # Append 1 trailing settle frame carrying the final frame's settled cut values
        last_ts, _, last_vals = frames[-1]
        out.write(f"#{last_ts + max(1, tick_period)} @pi\n")
        for k, v in last_vals.items():
            if k in cut_probes:
                out.write(f"{prefix}{k} {v}\n")
