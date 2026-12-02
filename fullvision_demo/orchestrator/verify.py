#!/usr/bin/env python3
"""
VCD Verification - 对比两个VCD文件
"""

from pathlib import Path
from typing import Dict, List, Tuple, Optional
import re
import logging

logging.basicConfig(level=logging.INFO, format='%(asctime)s - %(levelname)s - %(message)s')
logger = logging.getLogger(__name__)


class VCDParser:
    """支持层次化 $scope/$upscope 与 VCD 别名信号的解析器"""

    def __init__(self, filename: Path):
        self.filename = filename
        self.signals: Dict[str, int] = {}  # signal_id -> width
        self.signal_names: Dict[str, str] = {}  # signal_id -> canonical name (向后兼容)
        self.name_to_id: Dict[str, str] = {}  # canonical name -> signal_id
        self.full_name_to_id: Dict[str, str] = {}  # full scoped path -> signal_id
        self.values: Dict[int, Dict[str, str]] = {}  # time -> {signal_id -> value}
        self._has_dut_scope: bool = False

    def parse(self) -> bool:
        """解析VCD文件"""
        try:
            with open(self.filename, 'r') as f:
                content = f.read()

            self.signals.clear()
            self.signal_names.clear()
            self.name_to_id.clear()
            self.full_name_to_id.clear()
            self.values.clear()
            self._has_dut_scope = False

            # 逐token解析头部 $scope / $upscope / $var（支持多行或单行声明）
            enddef_idx = content.find('$enddefinitions')
            header_text = content[:enddef_idx] if enddef_idx != -1 else content
            body_text = content[enddef_idx:] if enddef_idx != -1 else ""

            header_token_re = re.compile(
                r'\$scope\s+\w+\s+(\S+)\s+\$end'
                r'|\$upscope\s+\$end'
                r'|\$var\s+\w+\s+(\d+)\s+(\S+)\s+(\S+)(?:\s+\[[^\]]*\])?\s+\$end'
            )

            scope_stack: List[str] = []
            raw_vars: List[Tuple[List[str], str, str, int]] = []

            for match in header_token_re.finditer(header_text):
                scope_name, width_str, sig_id, var_name = match.groups()
                if scope_name is not None:
                    scope_stack.append(scope_name)
                    if scope_name == 'dut':
                        self._has_dut_scope = True
                elif width_str is not None:
                    width = int(width_str)
                    self.signals[sig_id] = width
                    clean_var = var_name[1:] if var_name.startswith('\\') else var_name
                    raw_vars.append((list(scope_stack), clean_var, sig_id, width))
                else:
                    if scope_stack:
                        scope_stack.pop()

            # 规范化层次名：若存在 dut scope，则以 dut 为根（如 testbench.dut.u0.q 和 dut.u0.q 均规范为 u0.q）
            for scopes, var_name, sig_id, _ in raw_vars:
                full_path = ".".join(scopes + [var_name]) if scopes else var_name
                self.full_name_to_id[full_path] = sig_id

                if self._has_dut_scope:
                    if 'dut' in scopes:
                        dut_idx = scopes.index('dut')
                        rel_scopes = scopes[dut_idx + 1:]
                        canonical = ".".join(rel_scopes + [var_name]) if rel_scopes else var_name
                        self.name_to_id[canonical] = sig_id
                        if sig_id not in self.signal_names:
                            self.signal_names[sig_id] = canonical
                else:
                    rel_scopes = scopes[1:] if len(scopes) > 1 else []
                    canonical = ".".join(rel_scopes + [var_name]) if rel_scopes else var_name
                    self.name_to_id[canonical] = sig_id
                    if sig_id not in self.signal_names:
                        self.signal_names[sig_id] = canonical

            # 解析值变化
            lines = body_text.split('\n')
            current_time = 0
            in_values = False

            for line in lines:
                line = line.strip()
                if not line:
                    continue

                if line.startswith('$enddefinitions'):
                    in_values = True
                    continue

                if not in_values:
                    continue

                if line.startswith('#'):
                    current_time = int(line[1:])
                    if current_time not in self.values:
                        self.values[current_time] = {}
                    continue

                # 值变化
                if line.startswith('b'):
                    # 多位值: b<value> <id>
                    match = re.match(r'b(\S+)\s+(\S+)', line)
                    if match:
                        value, sig_id = match.groups()
                        if current_time in self.values:
                            self.values[current_time][sig_id] = value
                elif line[0] in '01xXzZ':
                    # 单位值: <value><id>
                    value = line[0]
                    sig_id = line[1:]
                    if current_time in self.values:
                        self.values[current_time][sig_id] = value

            return True

        except Exception as e:
            logger.error(f"Failed to parse VCD: {e}")
            return False

    def get_signal_value(self, signal_name: str, time: int) -> Optional[str]:
        """获取指定信号在指定时间的值"""
        sig_id = self.name_to_id.get(signal_name) or self.full_name_to_id.get(signal_name)
        if sig_id is None:
            for id_, name in self.signal_names.items():
                if name == signal_name:
                    sig_id = id_
                    break

        if sig_id is None:
            return None

        # 查找最近的值（VCD只在值变化时记录）
        latest_value = None
        for t in sorted(self.values.keys()):
            if t > time:
                break
            if sig_id in self.values[t]:
                latest_value = self.values[t][sig_id]

        return latest_value


class VCDComparator:
    """VCD文件比较器"""

    def __init__(self):
        self.differences: List[Tuple[int, str, str, str]] = []  # (time, signal, golden, completed)

    def compare(self, golden_vcd: Path, completed_vcd: Path) -> int:
        """
        比较两个VCD文件
        返回差异数量
        """
        self.differences.clear()

        # 解析两个VCD
        golden = VCDParser(golden_vcd)
        completed = VCDParser(completed_vcd)

        if not golden.parse():
            logger.error("Failed to parse golden VCD")
            return -1

        if not completed.parse():
            logger.error("Failed to parse completed VCD")
            return -1

        logger.info(f"Golden VCD: {len(golden.signals)} signals, {len(golden.values)} time points")
        logger.info(f"Completed VCD: {len(completed.signals)} signals, {len(completed.values)} time points")

        # 获取所有时间点
        all_times = set(golden.values.keys()) | set(completed.values.keys())

        # 获取共同信号（使用规范化层次名 name_to_id，避免 VCD 别名覆盖）
        golden_names = set(golden.name_to_id.keys())
        completed_names = set(completed.name_to_id.keys())
        common_names = sorted(golden_names & completed_names)

        logger.info(f"Common signals: {len(common_names)}")

        # 比较每个时间点的每个信号（预处理二进制前导零，避免 iverilog 省略前导 0 导致误报）
        for time in sorted(all_times):
            for name in common_names:
                golden_value = golden.get_signal_value(name, time)
                completed_value = completed.get_signal_value(name, time)

                if golden_value is not None and completed_value is not None:
                    sig_id = completed.name_to_id.get(name)
                    width = completed.signals.get(sig_id, 1) if sig_id else 1
                    if width > 1 and 'x' not in golden_value.lower() and 'z' not in golden_value.lower():
                        golden_value = golden_value.zfill(width)
                        completed_value = completed_value.zfill(width)

                if golden_value != completed_value:
                    self.differences.append((time, name, golden_value, completed_value))

        # 输出部分差异
        if self.differences:
            logger.info(f"Found {len(self.differences)} differences:")
            for diff in self.differences[:10]:
                time, name, g_val, c_val = diff
                logger.info(f"  t={time}: {name} golden={g_val} completed={c_val}")
            if len(self.differences) > 10:
                logger.info(f"  ... and {len(self.differences) - 10} more")

        return len(self.differences)

    def get_differences(self) -> List[Tuple[int, str, str, str]]:
        """获取所有差异"""
        return self.differences


def compare_vcd(golden_vcd: Path, completed_vcd: Path) -> int:
    """便捷函数：比较两个VCD文件"""
    comparator = VCDComparator()
    return comparator.compare(golden_vcd, completed_vcd)


def main():
    import argparse

    parser = argparse.ArgumentParser(description="Compare two VCD files")
    parser.add_argument("golden", help="Golden VCD file")
    parser.add_argument("completed", help="Completed VCD file")

    args = parser.parse_args()

    diff_count = compare_vcd(Path(args.golden), Path(args.completed))

    if diff_count == 0:
        print("PASS: VCD files match")
        return 0
    elif diff_count > 0:
        print(f"FAIL: {diff_count} differences found")
        return 1
    else:
        print("ERROR: Comparison failed")
        return 2


if __name__ == "__main__":
    exit(main())
