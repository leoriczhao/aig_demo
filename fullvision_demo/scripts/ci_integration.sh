#!/bin/bash
# FullVision Demo 集成测试 (本地与CI共用)
#
# 以 simple_alu 跑一遍真实流水线 (yosys + iverilog + VPI):
#   - 若 build/waveform_completion 存在: 跑完整流水线, 验证使用 --strict
#   - 否则: 运行到 gtech 仿真 (trace 采集) 为止
#
# 用法: scripts/ci_integration.sh [output_dir]   (默认: ci_output)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_DIR="$(dirname "$SCRIPT_DIR")"
OUT_DIR="${1:-ci_output}"
TOP=simple_alu

cd "$PROJECT_DIR"
rm -rf "$OUT_DIR"

if [ -x build/waveform_completion ]; then
    MODE_ARGS=()
else
    echo "::warning::waveform_completion not built; integration test stops after gtech simulation"
    MODE_ARGS=(--stop-after gtech_sim)
fi

python3 orchestrator/pipeline.py \
    --dut "designs/$TOP/$TOP.v" \
    --testbench "designs/$TOP/testbench.v" \
    --top "$TOP" \
    --output-dir "$OUT_DIR" \
    "${MODE_ARGS[@]}"

# 产物检查: 存在且非空
expected=(
    "$OUT_DIR/aig/${TOP}.aag"
    "$OUT_DIR/aig/${TOP}_gtech.v"
    "$OUT_DIR/aig/${TOP}_mapping.json"
    "$OUT_DIR/aig/${TOP}_signals.txt"
    "$OUT_DIR/vcd/${TOP}_golden.vcd"
    "$OUT_DIR/traces/${TOP}.trace"
)
if [ -x build/waveform_completion ]; then
    expected+=("$OUT_DIR/vcd/${TOP}_completed.vcd")
fi

status=0
for f in "${expected[@]}"; do
    if [ -s "$f" ]; then
        echo "OK      $f"
    else
        echo "MISSING $f"
        status=1
    fi
done

# 映射JSON须可解析且包含被采样信号
python3 - "$OUT_DIR/aig/${TOP}_mapping.json" <<'EOF' || status=1
import json, sys
mapping = json.load(open(sys.argv[1]))
sampled = [n for n, info in mapping["signals"].items() if info.get("is_sampled")]
print(f"mapping: {len(mapping['signals'])} signals, {len(sampled)} sampled")
sys.exit(0 if sampled else 1)
EOF

# 若已生成补全VCD, 严格校验所有未被优化掉的组合逻辑信号在全部采样时间点与golden 100%一致
if [ -x build/waveform_completion ] && [ -s "$OUT_DIR/vcd/${TOP}_completed.vcd" ]; then
    python3 - "$OUT_DIR/aig/${TOP}_mapping.json" \
              "$OUT_DIR/vcd/${TOP}_golden.vcd" \
              "$OUT_DIR/vcd/${TOP}_completed.vcd" <<'EOF' || status=1
import json, sys
from pathlib import Path
from orchestrator.verify import VCDParser

mapping = json.load(open(sys.argv[1]))
golden = VCDParser(Path(sys.argv[2]))
completed = VCDParser(Path(sys.argv[3]))
assert golden.parse() and completed.parse(), "Failed to parse VCDs"

def norm(val):
    return val.lower().replace("x", "0").replace("z", "0").lstrip("0") or "0"

comb_signals = [
    name for name, info in mapping["signals"].items()
    if not info.get("is_sampled", False)
    and all(b.get("node_type") != "optimized" for b in info.get("bits", []))
]
assert comb_signals, "No combinational signals found in mapping"

mismatches = []
checks = 0
for t in sorted(completed.values.keys()):
    for sig in comb_signals:
        gv = golden.get_signal_value(sig, t)
        cv = completed.get_signal_value(sig, t)
        if gv is None or cv is None:
            mismatches.append((t, sig, gv, cv))
            continue
        checks += 1
        if norm(gv) != norm(cv):
            mismatches.append((t, sig, gv, cv))

print(f"combinational check: {len(comb_signals)} signals, {checks} checks, {len(mismatches)} mismatches")
for m in mismatches[:10]:
    print(f"  MISMATCH t={m[0]} {m[1]}: golden={m[2]} completed={m[3]}")
sys.exit(0 if not mismatches else 1)
EOF
fi

exit $status
