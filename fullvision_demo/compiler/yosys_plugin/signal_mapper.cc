/*
 * FullVision Signal Mapper - Yosys Plugin
 *
 * 功能：在yosys综合过程中生成RTL信号到AIG节点的映射，并输出AIGER文件
 *
 * 使用方法：
 *   yosys -m signal_mapper.so -p "read_verilog design.v; synth; record_rtl_signals; write_signal_map mapping.json design.aag"
 */

#include "kernel/yosys.h"
#include "kernel/sigtools.h"
#include <fstream>
#include <vector>
#include <set>

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

// 全局变量：综合前记录的原始RTL信号名与位索引（仅存值，不存Wire*指针，避免opt删除wire后悬空）
namespace RecordRtlSignals {
    dict<std::string, std::vector<int>> saved_signals;
}

// 全局变量：cut_blackboxes 记录的伪主输入 -> 原始黑盒输出探针路径 (如 "__fv_bb_u_dmem_rdata" -> "u_dmem.rdata")
namespace CutBlackboxes {
    dict<std::string, std::string> probe_paths;
}

// 信号映射器
class SignalMapper {
public:
    Module *module;
    SigMap sigmap;

    // AIG构建
    dict<SigBit, int> aig_map;      // SigBit -> AIG literal
    std::vector<std::pair<int, int>> aig_ands;  // AND gates: (rhs0, rhs1)
    int next_aig_id;

    // 输入、latch和输出
    std::vector<SigBit> inputs;
    std::vector<SigBit> latches;    // latch当前状态 (Q)
    std::vector<SigBit> latch_next; // latch下一状态 (D)
    std::vector<SigBit> outputs;

    // RTL信号名
    dict<SigBit, std::string> rtl_names;
    dict<SigBit, std::string> latch_rtl_names;

    SignalMapper(Module *mod) : module(mod), sigmap(mod), next_aig_id(1) {
        aig_map[State::S0] = 0;
        aig_map[State::S1] = 1;
    }

    // 查找SigBit的RTL名称
    std::string find_rtl_name_for_bit(SigBit bit) {
        bit = sigmap(bit);

        // 1. 检查rtl_names
        if (rtl_names.count(bit))
            return rtl_names.at(bit);

        // 2. 检查公共wire
        for (auto wire : module->wires()) {
            if (wire->name[0] != '\\')
                continue;

            for (int i = 0; i < wire->width; i++) {
                SigBit wire_bit = sigmap(SigBit(wire, i));
                if (wire_bit == bit) {
                    std::string base_name = wire->name.str().substr(1);
                    if (wire->width == 1) {
                        return base_name;
                    } else {
                        return base_name + "[" + std::to_string(wire->start_offset + i) + "]";
                    }
                }
            }
        }

        // 4. 检查module连接
        for (auto &conn : module->connections()) {
            SigSpec lhs = conn.first;
            SigSpec rhs = conn.second;

            for (int i = 0; i < rhs.size() && i < lhs.size(); i++) {
                if (sigmap(rhs[i]) == bit) {
                    SigBit lhs_bit = lhs[i];
                    if (lhs_bit.wire && lhs_bit.wire->name[0] == '\\') {
                        std::string base_name = lhs_bit.wire->name.str().substr(1);
                        if (lhs_bit.wire->width == 1) {
                            return base_name;
                        } else {
                            return base_name + "[" + std::to_string(lhs_bit.wire->start_offset + lhs_bit.offset) + "]";
                        }
                    }
                }
            }
        }

        return "";
    }

    // 记录RTL信号名
    void record_rtl_names() {
        for (auto wire : module->wires()) {
            if (wire->name[0] == '\\') {
                std::string base_name = wire->name.str().substr(1);
                for (int i = 0; i < wire->width; i++) {
                    SigBit bit = sigmap(SigBit(wire, i));
                    if (wire->width == 1) {
                        rtl_names[bit] = base_name;
                    } else {
                        rtl_names[bit] = base_name + "[" + std::to_string(wire->start_offset + i) + "]";
                    }
                }
            }
        }
    }

    // 判断是否为门级DFF单元（支持异步/同步/带使能等各类Yosys内部DFF）
    static bool is_dff_cell(const Cell *cell) {
        std::string t = cell->type.str();
        return (t.rfind("\\$_DFF", 0) == 0 || t.rfind("\\$_SDFF", 0) == 0 ||
                t.rfind("$_DFF", 0) == 0 || t.rfind("$_SDFF", 0) == 0);
    }

    // 构建AIG
    void build_aig() {
        // 1. 收集输入
        for (auto wire : module->wires()) {
            if (wire->port_input) {
                for (int i = 0; i < wire->width; i++) {
                    SigBit bit = sigmap(SigBit(wire, i));
                    if (!aig_map.count(bit)) {
                        int lit = next_aig_id++ * 2;
                        aig_map[bit] = lit;
                        inputs.push_back(bit);
                    }
                }
            }
        }

        // 2. 收集DFF（支持各种类型，含async2sync后的$_DFF_P_/$_SDFF*）
        for (auto cell : module->cells()) {
            if (is_dff_cell(cell)) {
                SigBit q_bit = sigmap(cell->getPort(ID::Q)[0]);
                SigBit d_bit = sigmap(cell->getPort(ID::D)[0]);

                if (!aig_map.count(q_bit)) {
                    int lit = next_aig_id++ * 2;
                    aig_map[q_bit] = lit;
                    latches.push_back(q_bit);
                    latch_next.push_back(d_bit);

                    std::string rtl_name = find_rtl_name_for_bit(q_bit);
                    if (!rtl_name.empty()) {
                        latch_rtl_names[q_bit] = rtl_name;
                    }
                }
            }
        }

        // 3. 拓扑排序处理AND/NOT门
        std::set<Cell*> processed;
        bool changed = true;
        while (changed) {
            changed = false;
            for (auto cell : module->cells()) {
                if (processed.count(cell))
                    continue;

                if (cell->type == ID($_NOT_)) {
                    SigBit a = sigmap(cell->getPort(ID::A)[0]);
                    SigBit y = sigmap(cell->getPort(ID::Y)[0]);

                    if (aig_map.count(a) && !aig_map.count(y)) {
                        aig_map[y] = aig_map[a] ^ 1;
                        processed.insert(cell);
                        changed = true;
                    }
                }
                else if (cell->type == ID($_AND_)) {
                    SigBit a = sigmap(cell->getPort(ID::A)[0]);
                    SigBit b = sigmap(cell->getPort(ID::B)[0]);
                    SigBit y = sigmap(cell->getPort(ID::Y)[0]);

                    if (aig_map.count(a) && aig_map.count(b) && !aig_map.count(y)) {
                        int lit = next_aig_id++ * 2;
                        aig_map[y] = lit;
                        aig_ands.push_back({aig_map[a], aig_map[b]});
                        processed.insert(cell);
                        changed = true;
                    }
                }
            }
        }

        // 4. 收集输出
        for (auto wire : module->wires()) {
            if (wire->port_output) {
                for (int i = 0; i < wire->width; i++) {
                    SigBit bit = sigmap(SigBit(wire, i));
                    outputs.push_back(bit);
                }
            }
        }
    }

    // 确定AIG节点类型
    std::string get_aig_node_type(int aig_lit) {
        int aig_node = aig_lit / 2;
        if (aig_node == 0) return "constant";

        int num_inputs = inputs.size();
        int num_latches = latches.size();

        // 节点1到num_inputs是PI
        if (aig_node >= 1 && aig_node <= num_inputs) {
            return "input";
        }
        // 节点num_inputs+1到num_inputs+num_latches是latch
        if (aig_node >= num_inputs + 1 && aig_node <= num_inputs + num_latches) {
            return "latch";
        }
        // 其他是AND门
        return "and";
    }

    // 导出JSON映射 - 从RTL信号角度出发
    void export_json(const std::string &filename) {
        std::ofstream f(filename);

        int max_var = next_aig_id - 1;

        f << "{\n";
        f << "  \"aig_info\": {\n";
        f << "    \"num_inputs\": " << inputs.size() << ",\n";
        f << "    \"num_latches\": " << latches.size() << ",\n";
        f << "    \"num_outputs\": " << outputs.size() << ",\n";
        f << "    \"num_ands\": " << aig_ands.size() << ",\n";
        f << "    \"max_var\": " << max_var << "\n";
        f << "  },\n";

        // 收集所有RTL信号（从saved_names和当前公共wire）
        dict<std::string, std::vector<std::tuple<int, int, bool, std::string>>> all_signals;
        // tuple: (bit_idx, aig_node, inverted, node_type)

        // 1. 遍历所有当前公共wire
        for (auto wire : module->wires()) {
            if (wire->name[0] != '\\')
                continue;

            std::string base_name = wire->name.str().substr(1);

            for (int i = 0; i < wire->width; i++) {
                SigBit bit = sigmap(SigBit(wire, i));
                int bit_idx = wire->start_offset + i;

                // 查找这个bit的AIG映射
                if (aig_map.count(bit)) {
                    int aig_lit = aig_map[bit];
                    int aig_node = aig_lit / 2;
                    bool inverted = (aig_lit % 2) == 1;
                    std::string node_type = get_aig_node_type(aig_lit);

                    all_signals[base_name].push_back(
                        std::make_tuple(bit_idx, aig_node, inverted, node_type));
                } else {
                    // 信号被优化为常量或不存在于AIG
                    all_signals[base_name].push_back(
                        std::make_tuple(bit_idx, -1, false, "optimized"));
                }
            }
        }

        // 2. 补充综合前记录但已被优化移除的信号（直接标记为optimized，不解引用旧Wire*指针）
        for (auto &it : RecordRtlSignals::saved_signals) {
            const std::string &base_name = it.first;
            const std::vector<int> &saved_bits = it.second;

            for (int bit_idx : saved_bits) {
                bool already_recorded = false;
                if (all_signals.count(base_name)) {
                    for (auto &entry : all_signals[base_name]) {
                        if (std::get<0>(entry) == bit_idx) {
                            already_recorded = true;
                            break;
                        }
                    }
                }

                if (!already_recorded) {
                    all_signals[base_name].push_back(
                        std::make_tuple(bit_idx, -1, false, "optimized"));
                }
            }
        }

        // 输出信号映射
        f << "  \"signals\": {\n";

        bool first_signal = true;
        for (auto &it : all_signals) {
            if (!first_signal) f << ",\n";
            first_signal = false;

            const std::string &name = it.first;
            auto &bits = it.second;

            // 排序
            std::sort(bits.begin(), bits.end());

            // 计算width
            int width = 0;
            for (auto &b : bits) {
                width = std::max(width, std::get<0>(b) + 1);
            }

            // 确定主类型（大多数bit的类型）
            std::string main_type = "optimized";
            for (auto &b : bits) {
                std::string t = std::get<3>(b);
                if (t == "input" || t == "latch") {
                    main_type = t;
                    break;
                } else if (t == "and" && main_type == "optimized") {
                    main_type = t;
                }
            }

            // is_sampled: input和latch需要从trace采样
            bool is_sampled = (main_type == "input" || main_type == "latch");
            bool is_internal_state = (name.rfind("__fv_ff_", 0) == 0 ||
                                      name.rfind("__fv_bb_", 0) == 0);

            f << "    \"" << escape_json(name) << "\": {\n";
            f << "      \"width\": " << width << ",\n";
            f << "      \"type\": \"" << main_type << "\",\n";
            f << "      \"is_sampled\": " << (is_sampled ? "true" : "false") << ",\n";
            if (is_internal_state) {
                f << "      \"internal_state\": true,\n";
            }
            if (CutBlackboxes::probe_paths.count(name)) {
                f << "      \"probe_path\": \"" << escape_json(CutBlackboxes::probe_paths.at(name)) << "\",\n";
            }
            f << "      \"bits\": [";

            bool first_bit = true;
            for (auto &bit_info : bits) {
                if (!first_bit) f << ", ";
                first_bit = false;
                int bit_idx = std::get<0>(bit_info);
                int aig_node = std::get<1>(bit_info);
                bool inverted = std::get<2>(bit_info);
                std::string node_type = std::get<3>(bit_info);

                f << "{\"bit\": " << bit_idx
                  << ", \"aig_node\": " << aig_node
                  << ", \"inverted\": " << (inverted ? "true" : "false")
                  << ", \"node_type\": \"" << node_type << "\"}";
            }
            f << "]\n    }";
        }
        f << "\n  }\n";
        f << "}\n";
        f.close();

        log("Exported signal mapping to %s\n", filename.c_str());
        log("  Total RTL signals: %zu\n", all_signals.size());
        log("  Inputs: %zu, Latches: %zu, Outputs: %zu, ANDs: %zu\n",
            inputs.size(), latches.size(), outputs.size(), aig_ands.size());
    }

    // 收集信号用于导出
    void collect_signals_for_export(
        const std::vector<SigBit> &bits,
        const std::string &type,
        bool is_sampled,
        dict<std::string, std::tuple<std::string, bool, std::vector<std::tuple<int, int, bool>>>> &all_signals
    ) {
        for (size_t i = 0; i < bits.size(); i++) {
            SigBit bit = bits[i];
            std::string name = "unknown";
            int bit_idx = 0;
            std::string full_name;

            if (type == "latch" && latch_rtl_names.count(bit)) {
                full_name = latch_rtl_names[bit];
            } else if (rtl_names.count(bit)) {
                full_name = rtl_names[bit];
            }

            if (!full_name.empty()) {
                size_t bracket = full_name.find('[');
                if (bracket != std::string::npos) {
                    name = full_name.substr(0, bracket);
                    bit_idx = std::stoi(full_name.substr(bracket + 1));
                } else {
                    name = full_name;
                    bit_idx = 0;
                }
            } else {
                for (auto wire : module->wires()) {
                    for (int j = 0; j < wire->width; j++) {
                        if (sigmap(SigBit(wire, j)) == bit) {
                            name = wire->name.str();
                            if (name[0] == '\\') name = name.substr(1);
                            bit_idx = j;
                            goto found;
                        }
                    }
                }
                found:;
            }

            int aig_lit = aig_map.count(bit) ? aig_map[bit] : -1;
            int aig_node = aig_lit / 2;
            bool inverted = (aig_lit % 2) == 1;

            if (!all_signals.count(name)) {
                all_signals[name] = std::make_tuple(type, is_sampled, std::vector<std::tuple<int, int, bool>>());
            }
            std::get<2>(all_signals[name]).push_back(std::make_tuple(bit_idx, aig_node, inverted));
        }
    }

    // 导出AIGER格式（ASCII），包含symbol信息
    void export_aiger(const std::string &filename) {
        std::ofstream f(filename);

        int M = next_aig_id - 1;
        int I = inputs.size();
        int L = latches.size();
        int O = outputs.size();
        int A = aig_ands.size();

        f << "aag " << M << " " << I << " " << L << " " << O << " " << A << "\n";

        for (auto &bit : inputs) {
            f << aig_map[bit] << "\n";
        }

        for (size_t i = 0; i < latches.size(); i++) {
            int current_lit = aig_map[latches[i]];
            int next_lit = aig_map.count(latch_next[i]) ? aig_map[latch_next[i]] : 0;
            f << current_lit << " " << next_lit << "\n";
        }

        for (auto &bit : outputs) {
            int lit = aig_map.count(bit) ? aig_map[bit] : 0;
            f << lit << "\n";
        }

        int and_lit = (1 + I + L) * 2;
        for (auto &and_gate : aig_ands) {
            f << and_lit << " " << and_gate.first << " " << and_gate.second << "\n";
            and_lit += 2;
        }

        // 写入symbol section（AIGER格式规范）
        // 输入符号: i<idx> <name>
        for (size_t i = 0; i < inputs.size(); i++) {
            std::string name = get_signal_name(inputs[i]);
            if (!name.empty()) {
                f << "i" << i << " " << name << "\n";
            }
        }

        // Latch符号: l<idx> <name>
        for (size_t i = 0; i < latches.size(); i++) {
            std::string name;
            if (latch_rtl_names.count(latches[i])) {
                name = latch_rtl_names[latches[i]];
            } else {
                name = get_signal_name(latches[i]);
            }
            if (!name.empty()) {
                f << "l" << i << " " << name << "\n";
            }
        }

        // 输出符号: o<idx> <name>
        for (size_t i = 0; i < outputs.size(); i++) {
            std::string name = get_signal_name(outputs[i]);
            if (!name.empty()) {
                f << "o" << i << " " << name << "\n";
            }
        }

        f.close();

        log("Exported AIGER to %s\n", filename.c_str());
        log("  aag %d %d %d %d %d\n", M, I, L, O, A);
        log("  Symbols: %zu inputs, %zu latches, %zu outputs\n", inputs.size(), latches.size(), outputs.size());
    }

    // 获取信号名称
    std::string get_signal_name(SigBit bit) {
        // 1. 先检查rtl_names
        if (rtl_names.count(bit)) {
            return rtl_names[bit];
        }
        // 2. 尝试从wire获取
        for (auto wire : module->wires()) {
            if (wire->name[0] != '\\')
                continue;
            for (int i = 0; i < wire->width; i++) {
                if (sigmap(SigBit(wire, i)) == bit) {
                    std::string base_name = wire->name.str().substr(1);
                    if (wire->width == 1) {
                        return base_name;
                    } else {
                        return base_name + "[" + std::to_string(wire->start_offset + i) + "]";
                    }
                }
            }
        }
        return "";
    }

private:
    std::string escape_json(const std::string &s) {
        std::string result;
        for (char c : s) {
            if (c == '"') result += "\\\"";
            else if (c == '\\') result += "\\\\";
            else result += c;
        }
        return result;
    }
};

// Yosys Pass: 记录RTL信号名
struct RecordRtlSignalsPass : public Pass {
    RecordRtlSignalsPass() : Pass("record_rtl_signals", "Record RTL signal names for mapping") { }

    void execute(std::vector<std::string> args, RTLIL::Design *design) override {
        log_header(design, "Executing RECORD_RTL_SIGNALS pass.\n");
        extra_args(args, 1, design);

        RecordRtlSignals::saved_signals.clear();
        CutBlackboxes::probe_paths.clear();

        for (auto module : design->selected_modules()) {
            size_t total_bits = 0;

            for (auto wire : module->wires()) {
                if (wire->name[0] == '\\') {
                    std::string base_name = wire->name.str().substr(1);
                    auto &bits = RecordRtlSignals::saved_signals[base_name];
                    bits.clear();
                    for (int i = 0; i < wire->width; i++) {
                        bits.push_back(wire->start_offset + i);
                        total_bits++;
                    }
                }
            }

            log("Recorded %zu RTL signals (%zu bits) from module %s\n",
                RecordRtlSignals::saved_signals.size(), total_bits, log_id(module));
        }
    }
} RecordRtlSignalsPass;

// Yosys Pass: 为async2sync产生的内部DFF状态wire分配稳定公共名，供gtech与AIG共用
struct ExposeLatchesPass : public Pass {
    ExposeLatchesPass() : Pass("expose_latches", "Assign deterministic public names to internal DFF Q wires") { }

    void execute(std::vector<std::string> args, RTLIL::Design *design) override {
        log_header(design, "Executing EXPOSE_LATCHES pass.\n");
        extra_args(args, 1, design);

        for (auto module : design->selected_modules()) {
            SigMap sigmap(module);
            std::vector<Wire*> internal_q_wires;
            pool<Wire*> seen;

            for (auto cell : module->cells()) {
                if (!SignalMapper::is_dff_cell(cell))
                    continue;

                SigBit q_bit = sigmap(cell->getPort(ID::Q)[0]);
                if (q_bit.wire && q_bit.wire->name[0] != '\\' && !seen.count(q_bit.wire)) {
                    seen.insert(q_bit.wire);
                    internal_q_wires.push_back(q_bit.wire);
                }
            }

            // 稳定排序，保证每次综合命名一致
            std::sort(internal_q_wires.begin(), internal_q_wires.end(),
                [](const Wire *a, const Wire *b) { return a->name.str() < b->name.str(); });

            size_t idx = 0;
            for (Wire *w : internal_q_wires) {
                IdString new_name("\\__fv_ff_" + std::to_string(idx++));
                while (module->wire(new_name) != nullptr) {
                    new_name = IdString("\\__fv_ff_" + std::to_string(idx++));
                }
                module->rename(w, new_name);
            }

            log("Exposed %zu internal DFF state wire(s) in module %s\n",
                internal_q_wires.size(), log_id(module));
        }
    }
} ExposeLatchesPass;

// Yosys Pass: 切掉 blackbox (Memory / 黑盒 IP) 实例，将其输出端口提升为顶层伪输入 (Pseudo-PI)
struct CutBlackboxesPass : public Pass {
    CutBlackboxesPass() : Pass("cut_blackboxes", "Replace blackbox instances with pseudo-PI ports for offline replay/AIG") { }

    static std::string sanitize_ident(const std::string &s) {
        std::string out;
        out.reserve(s.size());
        for (char c : s) {
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                (c >= '0' && c <= '9') || c == '_') {
                out.push_back(c);
            } else {
                out.push_back('_');
            }
        }
        return out;
    }

    void execute(std::vector<std::string> args, RTLIL::Design *design) override {
        log_header(design, "Executing CUT_BLACKBOXES pass.\n");
        extra_args(args, 1, design);

        CutBlackboxes::probe_paths.clear();

        for (auto module : design->selected_modules()) {
            if (module->get_bool_attribute(ID::blackbox))
                continue;

            std::vector<Cell*> bb_cells;
            for (auto cell : module->cells()) {
                Module *bb_mod = design->module(cell->type);
                if (bb_mod && bb_mod->get_bool_attribute(ID::blackbox)) {
                    bb_cells.push_back(cell);
                }
            }

            if (bb_cells.empty()) {
                log("No blackbox instances found in module %s\n", log_id(module));
                continue;
            }

            std::sort(bb_cells.begin(), bb_cells.end(),
                [](const Cell *a, const Cell *b) { return a->name.str() < b->name.str(); });

            size_t pseudo_pi_count = 0;

            for (Cell *cell : bb_cells) {
                Module *bb_mod = design->module(cell->type);
                std::string inst_name = cell->name.str();
                if (!inst_name.empty() && inst_name[0] == '\\')
                    inst_name = inst_name.substr(1);
                std::string safe_inst = sanitize_ident(inst_name);

                // 按端口名排序，确保伪输入端口顺序稳定
                std::vector<IdString> port_ids;
                for (auto &conn : cell->connections()) {
                    port_ids.push_back(conn.first);
                }
                std::sort(port_ids.begin(), port_ids.end(),
                    [](const IdString &a, const IdString &b) { return a.str() < b.str(); });

                for (const IdString &port_id : port_ids) {
                    Wire *p_wire = bb_mod->wire(port_id);
                    if (!p_wire)
                        continue;

                    SigSpec sig = cell->getPort(port_id);
                    if (sig.empty())
                        continue;

                    std::string port_name = port_id.str();
                    if (!port_name.empty() && port_name[0] == '\\')
                        port_name = port_name.substr(1);

                    if (p_wire->port_output) {
                        std::string pseudo_name = "__fv_bb_" + safe_inst + "_" + sanitize_ident(port_name);
                        IdString wire_id("\\" + pseudo_name);
                        int suffix = 0;
                        while (module->wire(wire_id) != nullptr) {
                            pseudo_name = "__fv_bb_" + safe_inst + "_" + sanitize_ident(port_name) + "_" + std::to_string(suffix++);
                            wire_id = IdString("\\" + pseudo_name);
                        }

                        Wire *pseudo_pi = module->addWire(wire_id, sig.size());
                        pseudo_pi->port_input = true;
                        module->connect(sig, SigSpec(pseudo_pi));

                        CutBlackboxes::probe_paths[pseudo_name] = inst_name + "." + port_name;
                        pseudo_pi_count++;
                        log("  Cut blackbox output %s.%s (%d bits) -> pseudo-PI %s\n",
                            inst_name.c_str(), port_name.c_str(), sig.size(), pseudo_name.c_str());
                    } else if (p_wire->port_input) {
                        // 给输入锥加 keep 锚点，防止移除黑盒实例后 opt_clean 删掉驱动黑盒输入的组合逻辑
                        Wire *keep_anchor = module->addWire(NEW_ID, sig.size());
                        keep_anchor->set_bool_attribute(ID::keep);
                        module->connect(SigSpec(keep_anchor), sig);
                    }
                }

                module->remove(cell);
            }

            module->fixup_ports();
            log("Cut %zu blackbox instance(s) in module %s, created %zu pseudo-PI port(s)\n",
                bb_cells.size(), log_id(module), pseudo_pi_count);
        }
    }
} CutBlackboxesPass;

// Yosys Pass: 输出信号映射和AIGER
struct WriteSignalMapPass : public Pass {
    WriteSignalMapPass() : Pass("write_signal_map", "Write signal mapping JSON and AIGER file") { }

    void help() override {
        log("\n");
        log("    write_signal_map <json_filename> [aig_filename]\n");
        log("\n");
        log("Write a JSON file mapping RTL signal bits to AIG node IDs.\n");
        log("Optionally also write an AIGER file with matching node IDs.\n");
        log("\n");
    }

    void execute(std::vector<std::string> args, RTLIL::Design *design) override {
        log_header(design, "Executing WRITE_SIGNAL_MAP pass.\n");

        if (args.size() < 2 || args.size() > 3) {
            log_error("Usage: write_signal_map <json_filename> [aig_filename]\n");
        }

        std::string json_filename = args[1];
        std::string aig_filename = (args.size() >= 3) ? args[2] : "";

        for (auto module : design->selected_modules()) {
            SignalMapper mapper(module);

            mapper.record_rtl_names();
            mapper.build_aig();
            mapper.export_json(json_filename);

            if (!aig_filename.empty()) {
                mapper.export_aiger(aig_filename);
            }
        }
    }
} WriteSignalMapPass;

PRIVATE_NAMESPACE_END
