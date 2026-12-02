/*
 * FullVision Multi-FPGA Yosys Passes
 *
 * Implements:
 *   1. emit_elab_module_aigs <out_dir>
 *      Runs before `flatten` to replicate the real `elab` tool contract:
 *      - Uniquifies multi-instantiated modules so every instance has its own context
 *      - Tags every DFF bit with a stable attribute `(* fv_reg_id = "..." *)`
 *      - Builds one pure-combinational AIGER per instance (<sanitized_hier_path>.aag)
 *        with explicit PI kinds (top_input_port / mod_input_port / reg_output /
 *        blackbox_output / submod_output) and bit-level `port_bindings`
 *      - Writes <out_dir>/signal_map.json
 *
 *   2. partition_split -num_fpgas <N> -out_dir <dir> [-spec <file>] [-replicate_clocks]
 *      Runs after regular synthesis on the flattened `synth_gtech` module:
 *      - Assigns every cell to FPGA 0..N-1 (via spec rules or deterministic balanced split)
 *      - Optional combinational clock-cone replication into consuming FPGAs
 *      - Identifies cross-FPGA cuts with canonical driver dedup & inverter normalization
 *      - Detects cross-FPGA clock/arst cuts (`is_clock_cut`, `is_arst_cut`)
 *      - Emits global `synth_emu.v` (with probe wires for VPI), standalone `fpga_k_gtech.v`,
 *        `cut_table.json`, `fpga_k_meta.json`, and `reg_placement_map.json`
 */

#include "kernel/yosys.h"
#include "kernel/sigtools.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <map>
#include <queue>
#include <set>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <tuple>
#include <unordered_map>
#include <vector>

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

namespace MultiFpgaUtil
{

static bool is_dff_cell(const Cell *cell)
{
    std::string t = cell->type.str();
    return (t.rfind("\\$_DFF", 0) == 0 || t.rfind("\\$_SDFF", 0) == 0 ||
            t.rfind("$_DFF", 0) == 0 || t.rfind("$_SDFF", 0) == 0);
}

static bool is_comb_gate_cell(const Cell *cell)
{
    if (is_dff_cell(cell))
        return false;
    std::string t = cell->type.str();
    return (t.rfind("\\$_", 0) == 0 || t.rfind("$_", 0) == 0);
}

static std::string strip_bs(const std::string &s)
{
    if (!s.empty() && s[0] == '\\')
        return s.substr(1);
    return s;
}

static std::string sanitize_ident(const std::string &s)
{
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

static std::string escape_json(const std::string &s)
{
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n";  break;
        case '\r': out += "\\r";  break;
        case '\t': out += "\\t";  break;
        default:   out.push_back(c); break;
        }
    }
    return out;
}

static void mkdir_p(const std::string &dir)
{
    std::string cur;
    for (size_t i = 0; i < dir.size(); ++i) {
        cur.push_back(dir[i]);
        if (dir[i] == '/' && cur.size() > 1) {
            mkdir(cur.c_str(), 0755);
        }
    }
    if (!cur.empty()) {
        mkdir(cur.c_str(), 0755);
    }
}

static bool parse_reg_id(const std::string &fv_reg_id, std::string &base_name, int &bit_idx)
{
    size_t lb = fv_reg_id.rfind('[');
    size_t rb = fv_reg_id.rfind(']');
    if (lb != std::string::npos && rb != std::string::npos && rb == fv_reg_id.size() - 1 && lb < rb) {
        std::string num_str = fv_reg_id.substr(lb + 1, rb - lb - 1);
        bool all_digits = !num_str.empty();
        for (char c : num_str) {
            if (!std::isdigit(static_cast<unsigned char>(c))) {
                all_digits = false;
                break;
            }
        }
        if (all_digits) {
            base_name = fv_reg_id.substr(0, lb);
            bit_idx = std::stoi(num_str);
            return true;
        }
    }
    base_name = fv_reg_id;
    bit_idx = 0;
    return false;
}

} // namespace MultiFpgaUtil

// ============================================================================
// Pass 1: emit_elab_module_aigs <out_dir>
// ============================================================================

struct ElabPiInfo
{
    int aig_node = 0;
    std::string kind; // top_input_port, mod_input_port, reg_output, blackbox_output, submod_output
    std::string name;
    int bit = 0;
    std::string fv_reg_id;
    std::string source_inst;
    std::string source_port;
    std::string probe_path;
};

struct ElabBitEntry
{
    int bit = 0;
    int aig_node = 0;
    bool inv = false;
    bool undriven = false;
};

struct ElabSignalEntry
{
    std::string name;
    int width = 1;
    int lsb = 0;
    bool is_port_in = false;
    bool is_port_out = false;
    std::vector<ElabBitEntry> bits;
};

struct ElabPortBindingBit
{
    int bit = 0;
    int parent_aig_node = 0;
    bool parent_inv = false;
};

struct ElabPortBinding
{
    std::string child_inst;   // full hier_path of child
    std::string dir;          // "in" (parent -> child) or "out" (child -> parent)
    std::string child_port;
    std::vector<ElabPortBindingBit> bits; // for "in": parent_aig_node/inv driving child_port[bit]
                                          // for "out": parent_aig_node is parent PI node receiving child_port[bit]
};

struct ElabContextData
{
    std::string hier_path;    // e.g., "top" or "top.u_core0" or "top.u_core0.u_alu"
    std::string vcd_prefix;   // e.g., "" or "u_core0." or "u_core0.u_alu."
    std::string module_name;  // original RTL module name
    std::string aiger_file;   // basename e.g., "top__u_core0.aag"
    int num_inputs = 0;
    int num_outputs = 0;
    int num_ands = 0;
    int max_var = 0;
    std::vector<ElabPiInfo> pis;
    std::vector<ElabSignalEntry> signals;
    std::map<std::string, std::vector<ElabBitEntry>> port_outputs;
    std::vector<ElabPortBinding> port_bindings;
};

struct EmitElabModuleAigsPass : public Pass
{
    EmitElabModuleAigsPass()
        : Pass("emit_elab_module_aigs", "Emit per-instance Elab module AIGs, signal_map.json, and fv_reg_id tags") {}

    void help() override
    {
        log("\n");
        log("    emit_elab_module_aigs <out_dir>\n");
        log("\n");
        log("Run BEFORE `flatten` (after `proc`, `extract_memories`, `techmap`, `dfflegalize`).\n");
        log("Uniquifies multi-instantiated modules, tags every DFF bit with `fv_reg_id`,\n");
        log("and emits per-instance combinational AIGER files + signal_map.json.\n");
        log("\n");
    }

    static std::string find_local_dff_name(Module *mod, SigMap &sigmap, SigBit q_bit, int fallback_idx)
    {
        q_bit = sigmap(q_bit);
        std::vector<Wire*> pub_wires;
        for (Wire *w : mod->wires()) {
            if (w->name[0] == '\\')
                pub_wires.push_back(w);
        }
        std::sort(pub_wires.begin(), pub_wires.end(),
            [](const Wire *a, const Wire *b) { return a->name.str() < b->name.str(); });

        for (Wire *w : pub_wires) {
            for (int i = 0; i < w->width; ++i) {
                if (sigmap(SigBit(w, i)) == q_bit) {
                    std::string base = MultiFpgaUtil::strip_bs(w->name.str());
                    if (w->width == 1)
                        return base + "[0]";
                    return base + "[" + std::to_string(w->start_offset + i) + "]";
                }
            }
        }
        return "__fv_elab_dff_" + std::to_string(fallback_idx) + "[0]";
    }

    // Step 1: Uniquify multi-instantiated non-blackbox modules so every instance owns its Module*
    static void uniquify_recursive(
        RTLIL::Design *design,
        RTLIL::Module *mod,
        const std::string &hier_path,
        pool<RTLIL::Module*> &claimed_mods,
        dict<RTLIL::Module*, std::string> &orig_mod_names)
    {
        if (!orig_mod_names.count(mod)) {
            orig_mod_names[mod] = MultiFpgaUtil::strip_bs(mod->name.str());
        }

        std::vector<Cell*> sub_cells;
        for (Cell *c : mod->cells()) {
            Module *sub = design->module(c->type);
            if (sub != nullptr && !sub->get_bool_attribute(ID::blackbox)) {
                sub_cells.push_back(c);
            }
        }
        std::sort(sub_cells.begin(), sub_cells.end(),
            [](const Cell *a, const Cell *b) { return a->name.str() < b->name.str(); });

        for (Cell *c : sub_cells) {
            Module *sub = design->module(c->type);
            std::string inst_name = MultiFpgaUtil::strip_bs(c->name.str());
            std::string child_hier = hier_path + "." + inst_name;

            if (claimed_mods.count(sub)) {
                std::string orig_name = orig_mod_names.count(sub)
                    ? orig_mod_names[sub]
                    : MultiFpgaUtil::strip_bs(sub->name.str());
                std::string clone_name = "\\__fv_uniq_" + MultiFpgaUtil::sanitize_ident(child_hier);
                int suffix = 0;
                while (design->module(IdString(clone_name)) != nullptr) {
                    clone_name = "\\__fv_uniq_" + MultiFpgaUtil::sanitize_ident(child_hier) + "_" + std::to_string(suffix++);
                }
                Module *cloned = design->addModule(IdString(clone_name));
                sub->cloneInto(cloned);
                cloned->name = IdString(clone_name);
                c->type = cloned->name;
                sub = cloned;
                orig_mod_names[sub] = orig_name;
            }
            claimed_mods.insert(sub);
            uniquify_recursive(design, sub, child_hier, claimed_mods, orig_mod_names);
        }
    }

    // Step 2: Tag every DFF bit in `mod` with unique `fv_reg_id` and emit this context's AIG
    static void process_instance_recursive(
        RTLIL::Design *design,
        RTLIL::Module *mod,
        const std::string &hier_path,
        const std::string &vcd_prefix,
        bool is_root,
        const std::string &out_dir,
        const dict<RTLIL::Module*, std::string> &orig_mod_names,
        std::set<std::string> &used_reg_ids,
        std::vector<ElabContextData> &contexts)
    {
        // 1. Tag every DFF cell in `mod` with deterministic `fv_reg_id` + `keep`
        {
            SigMap sigmap(mod);
            std::vector<Cell*> dff_cells;
            for (Cell *c : mod->cells()) {
                if (MultiFpgaUtil::is_dff_cell(c))
                    dff_cells.push_back(c);
            }
            std::sort(dff_cells.begin(), dff_cells.end(),
                [](const Cell *a, const Cell *b) { return a->name.str() < b->name.str(); });

            int fallback_idx = 0;
            for (Cell *c : dff_cells) {
                SigBit q_bit = sigmap(c->getPort(ID::Q)[0]);
                std::string local_name = find_local_dff_name(mod, sigmap, q_bit, fallback_idx++);
                std::string reg_id = vcd_prefix + local_name;
                int dup = 0;
                while (used_reg_ids.count(reg_id)) {
                    reg_id = vcd_prefix + "__fv_dup_" + std::to_string(dup++) + "_" + local_name;
                }
                used_reg_ids.insert(reg_id);
                c->set_string_attribute(IdString("\\fv_reg_id"), reg_id);
                c->set_bool_attribute(ID::keep);
            }
        }

        // 2. Build this instance's pure-combinational AIG on a scratch clone of `mod`
        std::string scratch_name = "\\__fv_scratch_" + MultiFpgaUtil::sanitize_ident(hier_path);
        while (design->module(IdString(scratch_name)) != nullptr) {
            scratch_name += "_x";
        }
        Module *tmp = design->addModule(IdString(scratch_name));
        mod->cloneInto(tmp);
        tmp->name = IdString(scratch_name);

        // Record original public wires BEFORE adding synthetic cut wires
        struct OrigWireMeta {
            std::string name;
            Wire *wire;
            int width;
            int start_offset;
            bool port_input;
            bool port_output;
        };
        std::vector<OrigWireMeta> orig_wires;
        for (Wire *w : tmp->wires()) {
            if (w->name[0] != '\\')
                continue;
            OrigWireMeta m;
            m.name = MultiFpgaUtil::strip_bs(w->name.str());
            m.wire = w;
            m.width = w->width;
            m.start_offset = w->start_offset;
            m.port_input = w->port_input;
            m.port_output = w->port_output;
            orig_wires.push_back(m);
        }
        std::sort(orig_wires.begin(), orig_wires.end(),
            [](const OrigWireMeta &a, const OrigWireMeta &b) { return a.name < b.name; });

        // Replace submodule & blackbox cells in `tmp` with opaque cut PIs, saving input connections
        struct CutPiMeta {
            Wire *wire;
            std::string kind; // "blackbox_output" or "submod_output"
            std::string source_inst;
            std::string source_port;
            std::string probe_path;
            int start_offset = 0;
        };
        struct SavedSubInput {
            std::string child_inst;
            std::string child_port;
            Wire *anchor_wire;
            int start_offset = 0;
        };

        std::vector<CutPiMeta> cut_pis;
        std::vector<SavedSubInput> saved_sub_inputs;
        std::vector<Cell*> hier_cells;
        for (Cell *c : tmp->cells()) {
            Module *sub = design->module(c->type);
            if (sub != nullptr) {
                hier_cells.push_back(c);
            }
        }
        std::sort(hier_cells.begin(), hier_cells.end(),
            [](const Cell *a, const Cell *b) { return a->name.str() < b->name.str(); });

        int syn_pi_idx = 0;
        int syn_keep_idx = 0;
        for (Cell *c : hier_cells) {
            Module *sub = design->module(c->type);
            bool is_bb = sub->get_bool_attribute(ID::blackbox);
            std::string inst_name = MultiFpgaUtil::strip_bs(c->name.str());
            std::string child_hier = hier_path + "." + inst_name;
            std::string child_vcd = vcd_prefix + inst_name;

            std::vector<IdString> port_ids;
            for (auto &conn : c->connections()) {
                port_ids.push_back(conn.first);
            }
            std::sort(port_ids.begin(), port_ids.end(),
                [](const IdString &a, const IdString &b) { return a.str() < b.str(); });

            for (const IdString &pid : port_ids) {
                Wire *pw = sub->wire(pid);
                if (!pw)
                    continue;
                SigSpec sig = c->getPort(pid);
                if (sig.empty())
                    continue;
                std::string pname = MultiFpgaUtil::strip_bs(pid.str());

                if (pw->port_output) {
                    IdString wname("\\__fv_elab_pi_" + std::to_string(syn_pi_idx++));
                    Wire *piw = tmp->addWire(wname, sig.size());
                    piw->port_input = true;
                    tmp->connect(sig, SigSpec(piw));

                    CutPiMeta meta;
                    meta.wire = piw;
                    meta.kind = is_bb ? "blackbox_output" : "submod_output";
                    meta.source_inst = child_hier;
                    meta.source_port = pname;
                    meta.probe_path = child_vcd + "." + pname;
                    meta.start_offset = pw->start_offset;
                    cut_pis.push_back(meta);
                } else if (pw->port_input) {
                    IdString kname("\\__fv_elab_keep_" + std::to_string(syn_keep_idx++));
                    Wire *kw = tmp->addWire(kname, sig.size());
                    kw->set_bool_attribute(ID::keep);
                    tmp->connect(SigSpec(kw), sig);
                    if (!is_bb) {
                        SavedSubInput si;
                        si.child_inst = child_hier;
                        si.child_port = pname;
                        si.anchor_wire = kw;
                        si.start_offset = pw->start_offset;
                        saved_sub_inputs.push_back(si);
                    }
                }
            }
            tmp->remove(c);
        }
        tmp->fixup_ports();

        // Run pure cell-local aigmap on `tmp` (no destructive opt!)
        Pass::call_on_module(design, tmp, "aigmap");

        // Build pure-combinational AIGER (L = 0; all PIs = module inputs + DFF Qs + bb/submod outputs)
        SigMap tmap(tmp);
        dict<SigBit, int> aig_map;
        aig_map[State::S0] = 0;
        aig_map[State::S1] = 1;
        aig_map[State::Sx] = 0;
        aig_map[State::Sz] = 0;

        int next_var = 1;
        std::vector<int> pi_lits;
        std::vector<ElabPiInfo> pi_infos;

        auto alloc_pi = [&](SigBit bit, const ElabPiInfo &proto) -> int {
            bit = tmap(bit);
            if (aig_map.count(bit))
                return aig_map[bit] / 2;
            int node = next_var++;
            int lit = node * 2;
            aig_map[bit] = lit;
            pi_lits.push_back(lit);
            ElabPiInfo info = proto;
            info.aig_node = node;
            pi_infos.push_back(info);
            return node;
        };

        // (a) Original module input ports
        for (const auto &om : orig_wires) {
            if (!om.port_input)
                continue;
            for (int i = 0; i < om.width; ++i) {
                ElabPiInfo info;
                info.kind = is_root ? "top_input_port" : "mod_input_port";
                info.name = om.name;
                info.bit = om.start_offset + i;
                alloc_pi(SigBit(om.wire, i), info);
            }
        }

        // (b) Module DFF outputs (`reg_output`)
        std::vector<Cell*> tmp_dffs;
        for (Cell *c : tmp->cells()) {
            if (MultiFpgaUtil::is_dff_cell(c))
                tmp_dffs.push_back(c);
        }
        std::sort(tmp_dffs.begin(), tmp_dffs.end(), [](const Cell *a, const Cell *b) {
            std::string fa = a->has_attribute(IdString("\\fv_reg_id"))
                ? a->get_string_attribute(IdString("\\fv_reg_id")) : a->name.str();
            std::string fb = b->has_attribute(IdString("\\fv_reg_id"))
                ? b->get_string_attribute(IdString("\\fv_reg_id")) : b->name.str();
            return fa < fb;
        });

        for (Cell *c : tmp_dffs) {
            std::string reg_id = c->has_attribute(IdString("\\fv_reg_id"))
                ? c->get_string_attribute(IdString("\\fv_reg_id")) : MultiFpgaUtil::strip_bs(c->name.str());
            std::string rbase;
            int rbit = 0;
            MultiFpgaUtil::parse_reg_id(reg_id, rbase, rbit);

            ElabPiInfo info;
            info.kind = "reg_output";
            info.fv_reg_id = reg_id;
            info.name = rbase;
            info.bit = rbit;
            alloc_pi(c->getPort(ID::Q)[0], info);
        }

        // (c) Blackbox outputs & Submodule outputs
        std::vector<ElabPortBinding> port_bindings;
        for (const auto &cm : cut_pis) {
            ElabPortBinding out_bind;
            out_bind.child_inst = cm.source_inst;
            out_bind.dir = "out";
            out_bind.child_port = cm.source_port;

            for (int i = 0; i < cm.wire->width; ++i) {
                ElabPiInfo info;
                info.kind = cm.kind;
                info.source_inst = cm.source_inst;
                info.source_port = cm.source_port;
                info.probe_path = cm.probe_path;
                info.name = cm.source_port;
                info.bit = cm.start_offset + i;
                int node = alloc_pi(SigBit(cm.wire, i), info);
                if (cm.kind == "submod_output") {
                    ElabPortBindingBit bb;
                    bb.bit = cm.start_offset + i;
                    bb.parent_aig_node = node;
                    bb.parent_inv = false;
                    out_bind.bits.push_back(bb);
                }
            }
            if (cm.kind == "submod_output" && !out_bind.bits.empty()) {
                port_bindings.push_back(std::move(out_bind));
            }
        }

        // (d) Topological traversal of $_NOT_, $_BUF_, $_AND_
        std::vector<std::pair<int, int>> aig_ands;
        pool<Cell*> processed;
        std::vector<Cell*> gate_cells;
        for (Cell *c : tmp->cells()) {
            if (c->type == ID($_NOT_) || c->type == ID($_BUF_) || c->type == ID($_AND_)) {
                gate_cells.push_back(c);
            }
        }
        std::sort(gate_cells.begin(), gate_cells.end(),
            [](const Cell *a, const Cell *b) { return a->name.str() < b->name.str(); });

        bool changed = true;
        while (changed) {
            changed = false;
            for (Cell *c : gate_cells) {
                if (processed.count(c))
                    continue;
                if (c->type == ID($_NOT_)) {
                    SigBit a = tmap(c->getPort(ID::A)[0]);
                    SigBit y = tmap(c->getPort(ID::Y)[0]);
                    if (aig_map.count(a)) {
                        if (!aig_map.count(y))
                            aig_map[y] = aig_map[a] ^ 1;
                        processed.insert(c);
                        changed = true;
                    }
                } else if (c->type == ID($_BUF_)) {
                    SigBit a = tmap(c->getPort(ID::A)[0]);
                    SigBit y = tmap(c->getPort(ID::Y)[0]);
                    if (aig_map.count(a)) {
                        if (!aig_map.count(y))
                            aig_map[y] = aig_map[a];
                        processed.insert(c);
                        changed = true;
                    }
                } else if (c->type == ID($_AND_)) {
                    SigBit a = tmap(c->getPort(ID::A)[0]);
                    SigBit b = tmap(c->getPort(ID::B)[0]);
                    SigBit y = tmap(c->getPort(ID::Y)[0]);
                    if (aig_map.count(a) && aig_map.count(b)) {
                        if (!aig_map.count(y)) {
                            int lit = next_var++ * 2;
                            aig_map[y] = lit;
                            aig_ands.push_back({aig_map[a], aig_map[b]});
                        }
                        processed.insert(c);
                        changed = true;
                    }
                }
            }
        }

        // (e) Collect output literals (module output ports) + signal entries + child input bindings
        ElabContextData ctx;
        ctx.hier_path = hier_path;
        ctx.vcd_prefix = vcd_prefix;
        ctx.module_name = orig_mod_names.count(mod)
            ? orig_mod_names.at(mod)
            : MultiFpgaUtil::strip_bs(mod->name.str());
        ctx.aiger_file = MultiFpgaUtil::sanitize_ident(hier_path) + ".aag";
        ctx.num_inputs = static_cast<int>(pi_lits.size());
        ctx.num_ands = static_cast<int>(aig_ands.size());
        ctx.max_var = next_var - 1;
        ctx.pis = std::move(pi_infos);

        std::vector<int> out_lits;
        for (const auto &om : orig_wires) {
            ElabSignalEntry se;
            se.name = om.name;
            se.width = om.width;
            se.lsb = om.start_offset;
            se.is_port_in = om.port_input;
            se.is_port_out = om.port_output;

            for (int i = 0; i < om.width; ++i) {
                SigBit bit = tmap(SigBit(om.wire, i));
                ElabBitEntry be;
                be.bit = om.start_offset + i;
                if (aig_map.count(bit)) {
                    int lit = aig_map[bit];
                    be.aig_node = lit / 2;
                    be.inv = (lit & 1) != 0;
                    be.undriven = false;
                    if (om.port_output)
                        out_lits.push_back(lit);
                } else {
                    be.aig_node = 0;
                    be.inv = false;
                    be.undriven = true;
                    if (om.port_output)
                        out_lits.push_back(0);
                }
                se.bits.push_back(be);
            }
            if (om.port_output) {
                ctx.port_outputs[om.name] = se.bits;
            }
            ctx.signals.push_back(std::move(se));
        }

        // Record child submodule input port bindings (parent_aig_node -> child_port[bit])
        for (const auto &si : saved_sub_inputs) {
            ElabPortBinding in_bind;
            in_bind.child_inst = si.child_inst;
            in_bind.dir = "in";
            in_bind.child_port = si.child_port;
            for (int i = 0; i < si.anchor_wire->width; ++i) {
                SigBit bit = tmap(SigBit(si.anchor_wire, i));
                ElabPortBindingBit bb;
                bb.bit = si.start_offset + i;
                if (aig_map.count(bit)) {
                    int lit = aig_map[bit];
                    bb.parent_aig_node = lit / 2;
                    bb.parent_inv = (lit & 1) != 0;
                } else {
                    bb.parent_aig_node = 0;
                    bb.parent_inv = false;
                }
                in_bind.bits.push_back(bb);
            }
            port_bindings.push_back(std::move(in_bind));
        }
        ctx.port_bindings = std::move(port_bindings);
        ctx.num_outputs = static_cast<int>(out_lits.size());

        // Write pure-combinational AIGER file (<out_dir>/<sanitized_hier_path>.aag)
        {
            std::string aig_path = out_dir + "/" + ctx.aiger_file;
            std::ofstream af(aig_path);
            if (!af.is_open()) {
                log_error("Cannot open AIGER output file: %s\n", aig_path.c_str());
            }
            af << "aag " << ctx.max_var << " " << ctx.num_inputs << " 0 "
               << ctx.num_outputs << " " << ctx.num_ands << "\n";
            for (int lit : pi_lits) {
                af << lit << "\n";
            }
            for (int lit : out_lits) {
                af << lit << "\n";
            }
            int and_lit = (1 + ctx.num_inputs) * 2;
            for (const auto &g : aig_ands) {
                af << and_lit << " " << g.first << " " << g.second << "\n";
                and_lit += 2;
            }
            for (size_t i = 0; i < ctx.pis.size(); ++i) {
                const auto &p = ctx.pis[i];
                af << "i" << i << " " << p.kind << ":"
                   << (p.kind == "reg_output" ? p.fv_reg_id : (p.name + "[" + std::to_string(p.bit) + "]"))
                   << "\n";
            }
            af.close();
        }

        // Remove scratch module from design
        design->remove(tmp);

        log("  Elab AIG [%s] (%s): PIs=%d, ANDs=%d -> %s\n",
            ctx.hier_path.c_str(), ctx.module_name.c_str(),
            ctx.num_inputs, ctx.num_ands, ctx.aiger_file.c_str());

        contexts.push_back(std::move(ctx));

        // 3. Recurse into non-blackbox child instances of `mod`
        std::vector<Cell*> child_cells;
        for (Cell *c : mod->cells()) {
            Module *sub = design->module(c->type);
            if (sub != nullptr && !sub->get_bool_attribute(ID::blackbox)) {
                child_cells.push_back(c);
            }
        }
        std::sort(child_cells.begin(), child_cells.end(),
            [](const Cell *a, const Cell *b) { return a->name.str() < b->name.str(); });

        for (Cell *c : child_cells) {
            Module *sub = design->module(c->type);
            std::string inst_name = MultiFpgaUtil::strip_bs(c->name.str());
            process_instance_recursive(
                design, sub,
                hier_path + "." + inst_name,
                vcd_prefix + inst_name + ".",
                false,
                out_dir, orig_mod_names, used_reg_ids, contexts);
        }
    }

    static void write_signal_map_json(
        const std::string &json_path,
        const std::string &top_name,
        const std::vector<ElabContextData> &contexts)
    {
        std::ofstream f(json_path);
        if (!f.is_open()) {
            log_error("Cannot open signal_map.json for write: %s\n", json_path.c_str());
        }

        f << "{\n";
        f << "  \"version\": \"2.0\",\n";
        f << "  \"top_module\": \"" << MultiFpgaUtil::escape_json(top_name) << "\",\n";
        f << "  \"contexts\": [\n";

        for (size_t ci = 0; ci < contexts.size(); ++ci) {
            const auto &ctx = contexts[ci];
            if (ci > 0) f << ",\n";
            f << "    {\n";
            f << "      \"hier_path\": \"" << MultiFpgaUtil::escape_json(ctx.hier_path) << "\",\n";
            f << "      \"vcd_prefix\": \"" << MultiFpgaUtil::escape_json(ctx.vcd_prefix) << "\",\n";
            f << "      \"module_name\": \"" << MultiFpgaUtil::escape_json(ctx.module_name) << "\",\n";
            f << "      \"aiger_file\": \"" << MultiFpgaUtil::escape_json(ctx.aiger_file) << "\",\n";
            f << "      \"aig_stats\": {\"num_inputs\": " << ctx.num_inputs
              << ", \"num_outputs\": " << ctx.num_outputs
              << ", \"num_ands\": " << ctx.num_ands
              << ", \"max_var\": " << ctx.max_var << "},\n";

            // PIs
            f << "      \"pis\": [\n";
            for (size_t i = 0; i < ctx.pis.size(); ++i) {
                const auto &p = ctx.pis[i];
                if (i > 0) f << ",\n";
                f << "        {\"aig_node\": " << p.aig_node
                  << ", \"kind\": \"" << MultiFpgaUtil::escape_json(p.kind) << "\""
                  << ", \"name\": \"" << MultiFpgaUtil::escape_json(p.name) << "\""
                  << ", \"bit\": " << p.bit;
                if (!p.fv_reg_id.empty()) {
                    f << ", \"fv_reg_id\": \"" << MultiFpgaUtil::escape_json(p.fv_reg_id) << "\"";
                }
                if (!p.source_inst.empty()) {
                    f << ", \"source_inst\": \"" << MultiFpgaUtil::escape_json(p.source_inst) << "\""
                      << ", \"source_port\": \"" << MultiFpgaUtil::escape_json(p.source_port) << "\"";
                }
                if (!p.probe_path.empty()) {
                    f << ", \"probe_path\": \"" << MultiFpgaUtil::escape_json(p.probe_path) << "\"";
                }
                f << "}";
            }
            f << "\n      ],\n";

            // Signals
            f << "      \"signals\": {\n";
            for (size_t si = 0; si < ctx.signals.size(); ++si) {
                const auto &s = ctx.signals[si];
                if (si > 0) f << ",\n";
                f << "        \"" << MultiFpgaUtil::escape_json(s.name) << "\": {"
                  << "\"width\": " << s.width
                  << ", \"lsb\": " << s.lsb
                  << ", \"is_port_in\": " << (s.is_port_in ? "true" : "false")
                  << ", \"is_port_out\": " << (s.is_port_out ? "true" : "false")
                  << ", \"bits\": [";
                for (size_t bi = 0; bi < s.bits.size(); ++bi) {
                    if (bi > 0) f << ", ";
                    const auto &b = s.bits[bi];
                    f << "{\"bit\": " << b.bit
                      << ", \"aig_node\": " << b.aig_node
                      << ", \"inv\": " << (b.inv ? "true" : "false") << "}";
                }
                f << "]}";
            }
            f << "\n      },\n";

            // Port outputs
            f << "      \"port_outputs\": {\n";
            size_t poi = 0;
            for (const auto &kv : ctx.port_outputs) {
                if (poi++ > 0) f << ",\n";
                f << "        \"" << MultiFpgaUtil::escape_json(kv.first) << "\": [";
                for (size_t bi = 0; bi < kv.second.size(); ++bi) {
                    if (bi > 0) f << ", ";
                    const auto &b = kv.second[bi];
                    f << "{\"bit\": " << b.bit
                      << ", \"aig_node\": " << b.aig_node
                      << ", \"inv\": " << (b.inv ? "true" : "false") << "}";
                }
                f << "]";
            }
            f << "\n      },\n";

            // Port bindings
            f << "      \"port_bindings\": [\n";
            for (size_t pbi = 0; pbi < ctx.port_bindings.size(); ++pbi) {
                const auto &pb = ctx.port_bindings[pbi];
                if (pbi > 0) f << ",\n";
                f << "        {\"child_inst\": \"" << MultiFpgaUtil::escape_json(pb.child_inst) << "\""
                  << ", \"dir\": \"" << pb.dir << "\""
                  << ", \"child_port\": \"" << MultiFpgaUtil::escape_json(pb.child_port) << "\""
                  << ", \"bits\": [";
                for (size_t bi = 0; bi < pb.bits.size(); ++bi) {
                    if (bi > 0) f << ", ";
                    const auto &bb = pb.bits[bi];
                    f << "{\"bit\": " << bb.bit
                      << ", \"parent_aig_node\": " << bb.parent_aig_node
                      << ", \"parent_inv\": " << (bb.parent_inv ? "true" : "false") << "}";
                }
                f << "]}";
            }
            f << "\n      ]\n";
            f << "    }";
        }
        f << "\n  ]\n";
        f << "}\n";
        f.close();
    }

    void execute(std::vector<std::string> args, RTLIL::Design *design) override
    {
        log_header(design, "Executing EMIT_ELAB_MODULE_AIGS pass.\n");
        if (args.size() != 2) {
            log_error("Usage: emit_elab_module_aigs <out_dir>\n");
        }
        std::string out_dir = args[1];
        MultiFpgaUtil::mkdir_p(out_dir);

        RTLIL::Module *top = design->top_module();
        if (top == nullptr) {
            log_error("No top module set. Run `hierarchy -top <top>` first.\n");
        }

        std::string top_name = MultiFpgaUtil::strip_bs(top->name.str());
        pool<RTLIL::Module*> claimed_mods;
        dict<RTLIL::Module*, std::string> orig_mod_names;
        claimed_mods.insert(top);
        uniquify_recursive(design, top, top_name, claimed_mods, orig_mod_names);

        std::set<std::string> used_reg_ids;
        std::vector<ElabContextData> contexts;
        process_instance_recursive(
            design, top, top_name, "", true, out_dir, orig_mod_names, used_reg_ids, contexts);

        std::string json_path = out_dir + "/signal_map.json";
        write_signal_map_json(json_path, top_name, contexts);

        log("Emitted %zu Elab module AIG context(s) and %zu tagged DFF bit(s) to %s\n",
            contexts.size(), used_reg_ids.size(), out_dir.c_str());
    }
} EmitElabModuleAigsPass;

// ============================================================================
// Pass 2: partition_split -num_fpgas <N> -out_dir <dir> [-spec <file>] [-replicate_clocks]
// ============================================================================

struct PartitionSpec
{
    struct RegRule {
        std::string prefix;
        int bit_lo = -1;
        int bit_hi = -1;
        int fpga_id = 0;
    };
    struct PrefixRule {
        std::string prefix;
        int fpga_id = 0;
    };
    std::vector<RegRule> reg_rules;
    std::vector<PrefixRule> cell_rules;
    std::vector<PrefixRule> wire_rules; // assign driving cell by output wire name substring/prefix
    std::vector<PrefixRule> bb_rules;
    int default_fpga = -1; // -1 => balanced fallback

    bool load(const std::string &path)
    {
        std::ifstream f(path);
        if (!f.is_open())
            return false;
        std::string line;
        while (std::getline(f, line)) {
            size_t hash = line.find('#');
            if (hash != std::string::npos)
                line = line.substr(0, hash);
            std::istringstream iss(line);
            std::string cmd;
            if (!(iss >> cmd))
                continue;
            if (cmd == "reg_rule") {
                RegRule r;
                if (iss >> r.prefix >> r.bit_lo >> r.bit_hi >> r.fpga_id)
                    reg_rules.push_back(r);
            } else if (cmd == "cell_rule") {
                PrefixRule r;
                if (iss >> r.prefix >> r.fpga_id)
                    cell_rules.push_back(r);
            } else if (cmd == "wire_rule") {
                PrefixRule r;
                if (iss >> r.prefix >> r.fpga_id)
                    wire_rules.push_back(r);
            } else if (cmd == "bb_rule") {
                PrefixRule r;
                if (iss >> r.prefix >> r.fpga_id)
                    bb_rules.push_back(r);
            } else if (cmd == "default_fpga") {
                iss >> default_fpga;
            }
        }
        return true;
    }
};

struct PartitionSplitPass : public Pass
{
    PartitionSplitPass()
        : Pass("partition_split", "Gate-level multi-FPGA partition splitter for FullVision Scheme B") {}

    void help() override
    {
        log("\n");
        log("    partition_split -num_fpgas <N> -out_dir <dir> [-spec <file>] [-replicate_clocks]\n");
        log("\n");
        log("Splits the flattened top module into N standalone fpga_k_gtech.v modules,\n");
        log("writes synth_emu.v (with exposed probe wires for VPI), cut_table.json,\n");
        log("fpga_k_meta.json, and reg_placement_map.json.\n");
        log("\n");
    }

    static bool is_cell_output_port(RTLIL::Design *design, Cell *cell, IdString port_id)
    {
        if (cell->output(port_id))
            return true;
        Module *m = design->module(cell->type);
        if (m) {
            Wire *w = m->wire(port_id);
            if (w && w->port_output)
                return true;
        }
        return false;
    }

    static bool is_cell_input_port(RTLIL::Design *design, Cell *cell, IdString port_id)
    {
        if (cell->input(port_id))
            return true;
        Module *m = design->module(cell->type);
        if (m) {
            Wire *w = m->wire(port_id);
            if (w && w->port_input)
                return true;
        }
        return false;
    }

    void execute(std::vector<std::string> args, RTLIL::Design *design) override
    {
        log_header(design, "Executing PARTITION_SPLIT pass.\n");

        int num_fpgas = 2;
        std::string out_dir;
        std::string spec_file;
        bool replicate_clocks = false;

        size_t argidx;
        for (argidx = 1; argidx < args.size(); ++argidx) {
            if (args[argidx] == "-num_fpgas" && argidx + 1 < args.size()) {
                num_fpgas = std::stoi(args[++argidx]);
                continue;
            }
            if (args[argidx] == "-out_dir" && argidx + 1 < args.size()) {
                out_dir = args[++argidx];
                continue;
            }
            if (args[argidx] == "-spec" && argidx + 1 < args.size()) {
                spec_file = args[++argidx];
                continue;
            }
            if (args[argidx] == "-replicate_clocks") {
                replicate_clocks = true;
                continue;
            }
            break;
        }
        extra_args(args, argidx, design);

        if (out_dir.empty() || num_fpgas < 1) {
            log_error("Usage: partition_split -num_fpgas <N> -out_dir <dir> [-spec <file>] [-replicate_clocks]\n");
        }
        MultiFpgaUtil::mkdir_p(out_dir);

        PartitionSpec spec;
        if (!spec_file.empty()) {
            if (!spec.load(spec_file)) {
                log_error("Cannot open partition spec file: %s\n", spec_file.c_str());
            }
            log("Loaded partition spec from %s (%zu reg rules, %zu wire rules, %zu cell rules, %zu bb rules)\n",
                spec_file.c_str(), spec.reg_rules.size(), spec.wire_rules.size(),
                spec.cell_rules.size(), spec.bb_rules.size());
        }

        Module *top = design->top_module();
        if (top == nullptr) {
            log_error("No top module found.\n");
        }
        SigMap sigmap(top);

        // Map canonical SigBit -> public wire names (for wire_rule matching)
        dict<SigBit, std::vector<std::string>> bit_pub_names;
        for (Wire *w : top->wires()) {
            if (w->name[0] != '\\')
                continue;
            std::string bname = MultiFpgaUtil::strip_bs(w->name.str());
            for (int i = 0; i < w->width; ++i) {
                bit_pub_names[sigmap(SigBit(w, i))].push_back(bname);
            }
        }

        // Collect all cells deterministically
        std::vector<Cell*> all_cells;
        for (Cell *c : top->cells()) {
            all_cells.push_back(c);
        }
        std::sort(all_cells.begin(), all_cells.end(),
            [](const Cell *a, const Cell *b) { return a->name.str() < b->name.str(); });

        // 1. Assign every cell to FPGA 0..N-1
        dict<Cell*, int> cell_fpga;

        for (size_t idx = 0; idx < all_cells.size(); ++idx) {
            Cell *c = all_cells[idx];
            Module *sub = design->module(c->type);
            bool is_bb = (sub != nullptr && sub->get_bool_attribute(ID::blackbox));
            std::string cname = MultiFpgaUtil::strip_bs(c->name.str());
            int assigned = -1;

            // (a) Check blackbox rules
            if (is_bb) {
                for (const auto &r : spec.bb_rules) {
                    if (cname.rfind(r.prefix, 0) == 0 || cname.find(r.prefix) != std::string::npos) {
                        assigned = r.fpga_id;
                        break;
                    }
                }
            }

            // (b) Check DFF fv_reg_id rules
            if (assigned < 0 && MultiFpgaUtil::is_dff_cell(c) && c->has_attribute(IdString("\\fv_reg_id"))) {
                std::string reg_id = c->get_string_attribute(IdString("\\fv_reg_id"));
                std::string rbase;
                int rbit = 0;
                MultiFpgaUtil::parse_reg_id(reg_id, rbase, rbit);
                for (const auto &r : spec.reg_rules) {
                    if (rbase == r.prefix || rbase.rfind(r.prefix, 0) == 0) {
                        if (r.bit_lo < 0 || (rbit >= r.bit_lo && rbit <= r.bit_hi)) {
                            assigned = r.fpga_id;
                            break;
                        }
                    }
                }
            }

            // (c) Check output wire rules (lets spec place combinational cones by RTL hierarchy prefix!)
            if (assigned < 0 && !spec.wire_rules.empty()) {
                for (auto &conn : c->connections()) {
                    if (!is_cell_output_port(design, c, conn.first))
                        continue;
                    for (SigBit sb : sigmap(conn.second)) {
                        if (bit_pub_names.count(sb)) {
                            for (const std::string &wn : bit_pub_names[sb]) {
                                for (const auto &r : spec.wire_rules) {
                                    if (wn.rfind(r.prefix, 0) == 0) {
                                        assigned = r.fpga_id;
                                        break;
                                    }
                                }
                                if (assigned >= 0) break;
                            }
                        }
                        if (assigned >= 0) break;
                    }
                    if (assigned >= 0) break;
                }
            }

            // (d) Check cell name prefix rules
            if (assigned < 0) {
                for (const auto &r : spec.cell_rules) {
                    if (cname.rfind(r.prefix, 0) == 0 || cname.find(r.prefix) != std::string::npos) {
                        assigned = r.fpga_id;
                        break;
                    }
                }
            }

            // (e) Fallback: default_fpga or balanced chunk assignment
            if (assigned < 0) {
                if (spec.default_fpga >= 0) {
                    assigned = spec.default_fpga % num_fpgas;
                } else {
                    // Balanced chunking by sorted cell index
                    assigned = static_cast<int>((idx * num_fpgas) / std::max<size_t>(1, all_cells.size()));
                }
            }
            assigned = ((assigned % num_fpgas) + num_fpgas) % num_fpgas;
            cell_fpga[c] = assigned;
        }

        // Build driver map for canonical SigBits: SigBit -> driving Cell*
        dict<SigBit, Cell*> bit_driver_cell;
        pool<SigBit> top_pi_bits;
        for (Wire *w : top->wires()) {
            if (w->port_input) {
                for (int i = 0; i < w->width; ++i)
                    top_pi_bits.insert(sigmap(SigBit(w, i)));
            }
        }
        for (Cell *c : all_cells) {
            for (auto &conn : c->connections()) {
                if (!is_cell_output_port(design, c, conn.first))
                    continue;
                for (SigBit sb : sigmap(conn.second)) {
                    if (sb.wire != nullptr)
                        bit_driver_cell[sb] = c;
                }
            }
        }

        // 2. Per-FPGA cell sets (allowing combinational clock-cone replication into consuming FPGAs)
        std::vector<pool<Cell*>> fpga_cells(num_fpgas);
        for (Cell *c : all_cells) {
            fpga_cells[cell_fpga[c]].insert(c);
        }

        int replicated_clock_gates = 0;
        if (replicate_clocks) {
            for (int k = 0; k < num_fpgas; ++k) {
                std::queue<SigBit> q;
                pool<SigBit> visited;
                for (Cell *c : fpga_cells[k]) {
                    if (!MultiFpgaUtil::is_dff_cell(c))
                        continue;
                    if (c->hasPort(ID::C)) {
                        SigBit cb = sigmap(c->getPort(ID::C)[0]);
                        if (!visited.count(cb)) {
                            visited.insert(cb);
                            q.push(cb);
                        }
                    }
                }
                while (!q.empty()) {
                    SigBit cur = q.front();
                    q.pop();
                    if (top_pi_bits.count(cur) || !bit_driver_cell.count(cur))
                        continue;
                    Cell *drv = bit_driver_cell[cur];
                    if (!MultiFpgaUtil::is_comb_gate_cell(drv))
                        continue; // stop at DFF Q or blackbox
                    if (!fpga_cells[k].count(drv)) {
                        fpga_cells[k].insert(drv);
                        replicated_clock_gates++;
                    }
                    for (auto &conn : drv->connections()) {
                        if (!is_cell_input_port(design, drv, conn.first))
                            continue;
                        for (SigBit inb : sigmap(conn.second)) {
                            if (inb.wire != nullptr && !visited.count(inb)) {
                                visited.insert(inb);
                                q.push(inb);
                            }
                        }
                    }
                }
            }
            log("Clock-cone replication copied %d combinational gate(s) across FPGAs\n", replicated_clock_gates);
        }

        // 3. Identify Blackbox outputs (shared across any consuming FPGA without duplicate cuts!)
        struct BbOutputInfo {
            std::string pseudo_name;   // __fv_bb_<safe_inst>_<port>
            std::string probe_wire;    // __fv_bb_probe_<safe_inst>_<port> (added to synth_emu.v)
            std::string bb_inst_vcd;   // e.g. u_dmem
            std::string bb_port;
            int owner_fpga = 0;
            int width = 1;
            int start_offset = 0;
            SigSpec sig;               // canonical SigSpec in top
        };
        std::vector<BbOutputInfo> bb_outputs;
        dict<SigBit, std::pair<int, int>> bit_to_bb_out; // SigBit -> (bb_out_idx, bit_offset)

        for (Cell *c : all_cells) {
            Module *sub = design->module(c->type);
            if (sub == nullptr || !sub->get_bool_attribute(ID::blackbox))
                continue;
            std::string inst_name = MultiFpgaUtil::strip_bs(c->name.str());
            std::string safe_inst = MultiFpgaUtil::sanitize_ident(inst_name);

            std::vector<IdString> pids;
            for (auto &conn : c->connections())
                pids.push_back(conn.first);
            std::sort(pids.begin(), pids.end(),
                [](const IdString &a, const IdString &b) { return a.str() < b.str(); });

            for (IdString pid : pids) {
                Wire *pw = sub->wire(pid);
                if (!pw || !pw->port_output)
                    continue;
                SigSpec sig = sigmap(c->getPort(pid));
                if (sig.empty())
                    continue;
                std::string pname = MultiFpgaUtil::strip_bs(pid.str());

                BbOutputInfo info;
                info.pseudo_name = "__fv_bb_" + safe_inst + "_" + MultiFpgaUtil::sanitize_ident(pname);
                info.probe_wire = "__fv_bb_probe_" + safe_inst + "_" + MultiFpgaUtil::sanitize_ident(pname);
                info.bb_inst_vcd = inst_name;
                info.bb_port = pname;
                info.owner_fpga = cell_fpga[c];
                info.width = sig.size();
                info.start_offset = pw->start_offset;
                info.sig = sig;

                int idx = static_cast<int>(bb_outputs.size());
                for (int i = 0; i < sig.size(); ++i) {
                    if (sig[i].wire != nullptr)
                        bit_to_bb_out[sig[i]] = {idx, i};
                }
                bb_outputs.push_back(std::move(info));
            }
        }

        // 4. Identify Cross-FPGA cuts (canonical driver dedup + $_NOT_ polarity normalization)
        std::vector<pool<SigBit>> fpga_locally_driven(num_fpgas);

        for (int k = 0; k < num_fpgas; ++k) {
            for (Cell *c : fpga_cells[k]) {
                Module *sub = design->module(c->type);
                if (sub != nullptr && sub->get_bool_attribute(ID::blackbox))
                    continue; // blackbox outputs come from bb_outputs Pseudo-PIs
                for (auto &conn : c->connections()) {
                    if (!is_cell_output_port(design, c, conn.first))
                        continue;
                    for (SigBit sb : sigmap(conn.second)) {
                        if (sb.wire != nullptr)
                            fpga_locally_driven[k].insert(sb);
                    }
                }
            }
        }

        // Collect all external non-PI, non-BB SigBits consumed by each FPGA k
        dict<SigBit, std::set<int>> cut_consumers;
        std::vector<SigBit> ordered_cut_candidates;
        pool<SigBit> seen_candidate;

        for (int k = 0; k < num_fpgas; ++k) {
            std::vector<Cell*> kcells(fpga_cells[k].begin(), fpga_cells[k].end());
            std::sort(kcells.begin(), kcells.end(),
                [](const Cell *a, const Cell *b) { return a->name.str() < b->name.str(); });

            for (Cell *c : kcells) {
                Module *sub = design->module(c->type);
                if (sub != nullptr && sub->get_bool_attribute(ID::blackbox))
                    continue; // blackboxes are removed in fpga_k_gtech.v
                for (auto &conn : c->connections()) {
                    if (!is_cell_input_port(design, c, conn.first))
                        continue;
                    for (SigBit sb : sigmap(conn.second)) {
                        if (sb.wire == nullptr)
                            continue; // constant
                        if (top_pi_bits.count(sb))
                            continue; // global top PI
                        if (bit_to_bb_out.count(sb))
                            continue; // blackbox Pseudo-PI
                        if (fpga_locally_driven[k].count(sb))
                            continue; // driven locally on FPGA k
                        cut_consumers[sb].insert(k);
                        if (!seen_candidate.count(sb)) {
                            seen_candidate.insert(sb);
                            ordered_cut_candidates.push_back(sb);
                        }
                    }
                }
            }
        }

        struct CutEntry {
            int cut_id = 0;
            SigBit canonical_bit;
            std::string probe_wire;   // __fv_cut_out_<id>
            std::string pseudo_pi;    // __fv_cut_in_<id>
            int src_fpga = 0;
            bool src_is_dff = false;
            std::set<int> dst_fpgas;
            bool is_clock_cut = false;
            bool is_arst_cut = false;
        };

        std::vector<CutEntry> cuts;
        dict<SigBit, std::pair<int, bool>> bit_to_cut; // SigBit -> (cut_id, needs_local_inv)

        // First pass: assign canonical cuts (deferring $_NOT_(u) when u is also a cut candidate)
        std::vector<SigBit> deferred_nots;
        for (SigBit sb : ordered_cut_candidates) {
            Cell *drv = bit_driver_cell.count(sb) ? bit_driver_cell[sb] : nullptr;
            if (drv && drv->type == ID($_NOT_)) {
                SigBit u = sigmap(drv->getPort(ID::A)[0]);
                if (seen_candidate.count(u) && bit_driver_cell.count(u) &&
                    cell_fpga[bit_driver_cell[u]] == cell_fpga[drv]) {
                    deferred_nots.push_back(sb);
                    continue;
                }
            }
            CutEntry ce;
            ce.cut_id = static_cast<int>(cuts.size());
            ce.canonical_bit = sb;
            ce.probe_wire = "__fv_cut_out_" + std::to_string(ce.cut_id);
            ce.pseudo_pi = "__fv_cut_in_" + std::to_string(ce.cut_id);
            ce.src_fpga = drv ? cell_fpga[drv] : 0;
            ce.src_is_dff = drv ? MultiFpgaUtil::is_dff_cell(drv) : false;
            ce.dst_fpgas = cut_consumers[sb];
            bit_to_cut[sb] = {ce.cut_id, false};
            cuts.push_back(std::move(ce));
        }

        // Second pass: bind deferred $_NOT_(u) cuts to canonical cut u with inv = true
        for (SigBit sb : deferred_nots) {
            Cell *drv = bit_driver_cell[sb];
            SigBit u = sigmap(drv->getPort(ID::A)[0]);
            if (bit_to_cut.count(u)) {
                int cid = bit_to_cut[u].first;
                bool inv = !bit_to_cut[u].second;
                bit_to_cut[sb] = {cid, inv};
                for (int dst : cut_consumers[sb])
                    cuts[cid].dst_fpgas.insert(dst);
            } else {
                CutEntry ce;
                ce.cut_id = static_cast<int>(cuts.size());
                ce.canonical_bit = sb;
                ce.probe_wire = "__fv_cut_out_" + std::to_string(ce.cut_id);
                ce.pseudo_pi = "__fv_cut_in_" + std::to_string(ce.cut_id);
                ce.src_fpga = cell_fpga[drv];
                ce.src_is_dff = false;
                ce.dst_fpgas = cut_consumers[sb];
                bit_to_cut[sb] = {ce.cut_id, false};
                cuts.push_back(std::move(ce));
            }
        }

        // 5. Assign deterministic local DFF handles __fv_ff_p<k>_<j> and record M_part_reg
        struct LocalDffInfo {
            Cell *cell = nullptr;
            std::string local_name; // __fv_ff_p<k>_<j>
            std::string fv_reg_id;
            int fpga_id = 0;
            SigBit orig_q;
        };
        std::vector<std::vector<LocalDffInfo>> fpga_dffs(num_fpgas);

        for (int k = 0; k < num_fpgas; ++k) {
            std::vector<Cell*> kdffs;
            for (Cell *c : fpga_cells[k]) {
                if (MultiFpgaUtil::is_dff_cell(c))
                    kdffs.push_back(c);
            }
            std::sort(kdffs.begin(), kdffs.end(), [](const Cell *a, const Cell *b) {
                std::string fa = a->has_attribute(IdString("\\fv_reg_id"))
                    ? a->get_string_attribute(IdString("\\fv_reg_id")) : a->name.str();
                std::string fb = b->has_attribute(IdString("\\fv_reg_id"))
                    ? b->get_string_attribute(IdString("\\fv_reg_id")) : b->name.str();
                return fa < fb;
            });
            for (size_t j = 0; j < kdffs.size(); ++j) {
                Cell *c = kdffs[j];
                LocalDffInfo info;
                info.cell = c;
                info.local_name = "__fv_ff_p" + std::to_string(k) + "_" + std::to_string(j);
                info.fv_reg_id = c->has_attribute(IdString("\\fv_reg_id"))
                    ? c->get_string_attribute(IdString("\\fv_reg_id")) : "";
                info.fpga_id = k;
                info.orig_q = sigmap(c->getPort(ID::Q)[0]);
                fpga_dffs[k].push_back(std::move(info));
            }
        }

        // 6. Expose probe wires on `top` and write global `synth_emu.v` for VPI trace collection
        for (const auto &ce : cuts) {
            IdString wname("\\" + ce.probe_wire);
            if (top->wire(wname) == nullptr) {
                Wire *w = top->addWire(wname, 1);
                w->set_bool_attribute(ID::keep);
                top->connect(SigSpec(w), SigSpec(ce.canonical_bit));
            }
        }
        for (const auto &bb : bb_outputs) {
            IdString wname("\\" + bb.probe_wire);
            if (top->wire(wname) == nullptr) {
                Wire *w = top->addWire(wname, bb.width);
                w->set_bool_attribute(ID::keep);
                top->connect(SigSpec(w), bb.sig);
            }
        }
        for (int k = 0; k < num_fpgas; ++k) {
            for (const auto &d : fpga_dffs[k]) {
                IdString wname("\\" + d.local_name);
                if (top->wire(wname) == nullptr) {
                    Wire *w = top->addWire(wname, 1);
                    w->set_bool_attribute(ID::keep);
                    top->connect(SigSpec(w), SigSpec(d.orig_q));
                }
            }
        }

        std::string synth_emu_path = out_dir + "/synth_emu.v";
        design->selection_stack.push_back(RTLIL::Selection(false));
        design->selection_stack.back().selected_modules.insert(top->name);
        Pass::call(design, "write_verilog -noattr -selected " + synth_emu_path);
        design->selection_stack.pop_back();
        log("Wrote global emu netlist with VPI probes to %s\n", synth_emu_path.c_str());

        // 7. Build each standalone `fpga_k_gtech.v`, detect clock/arst cuts, and emit `fpga_k_meta.json`
        std::string top_base = MultiFpgaUtil::strip_bs(top->name.str());

        for (int k = 0; k < num_fpgas; ++k) {
            std::string mod_name = top_base + "_fpga_" + std::to_string(k);
            IdString mod_id("\\" + mod_name);
            if (design->module(mod_id) != nullptr) {
                design->remove(design->module(mod_id));
            }
            Module *fmod = design->addModule(mod_id);

            dict<SigBit, SigBit> bit_map; // canonical top SigBit -> SigBit in fmod
            bit_map[State::S0] = State::S0;
            bit_map[State::S1] = State::S1;

            std::vector<std::pair<std::string, int>> meta_top_pis;
            std::vector<std::pair<std::string, int>> meta_bb_pis;
            std::vector<std::string> meta_cut_ins;
            std::set<int> meta_clock_cut_ids;
            std::set<int> meta_arst_cut_ids;

            // Identify which top PI wires are actually referenced by FPGA k
            pool<SigBit> k_used_bits;
            for (Cell *c : fpga_cells[k]) {
                Module *sub = design->module(c->type);
                if (sub != nullptr && sub->get_bool_attribute(ID::blackbox))
                    continue;
                for (auto &conn : c->connections()) {
                    for (SigBit sb : sigmap(conn.second)) {
                        if (sb.wire != nullptr)
                            k_used_bits.insert(sb);
                    }
                }
            }

            // (a) Create local top PI ports
            std::vector<Wire*> top_in_wires;
            for (Wire *w : top->wires()) {
                if (w->port_input)
                    top_in_wires.push_back(w);
            }
            std::sort(top_in_wires.begin(), top_in_wires.end(),
                [](const Wire *a, const Wire *b) { return a->name.str() < b->name.str(); });

            for (Wire *w : top_in_wires) {
                bool needed = false;
                for (int i = 0; i < w->width; ++i) {
                    if (k_used_bits.count(sigmap(SigBit(w, i)))) {
                        needed = true;
                        break;
                    }
                }
                if (!needed)
                    continue;
                Wire *nw = fmod->addWire(w->name, w->width);
                nw->start_offset = w->start_offset;
                nw->port_input = true;
                for (int i = 0; i < w->width; ++i) {
                    bit_map[sigmap(SigBit(w, i))] = SigBit(nw, i);
                }
                meta_top_pis.push_back({MultiFpgaUtil::strip_bs(w->name.str()), w->width});
            }

            // (b) Create local Blackbox Pseudo-PI ports (if any bit consumed by FPGA k)
            for (size_t bi = 0; bi < bb_outputs.size(); ++bi) {
                const auto &bb = bb_outputs[bi];
                bool needed = false;
                for (int i = 0; i < bb.width; ++i) {
                    if (k_used_bits.count(bb.sig[i])) {
                        needed = true;
                        break;
                    }
                }
                if (!needed)
                    continue;
                Wire *nw = fmod->addWire(IdString("\\" + bb.pseudo_name), bb.width);
                nw->start_offset = bb.start_offset;
                nw->port_input = true;
                for (int i = 0; i < bb.width; ++i) {
                    bit_map[bb.sig[i]] = SigBit(nw, i);
                }
                meta_bb_pis.push_back({bb.pseudo_name, bb.width});
            }

            // (c) Create local Cut-In Pseudo-PI ports (for canonical cuts entering FPGA k)
            dict<int, Wire*> cut_id_to_wire;
            for (const auto &ce : cuts) {
                if (!ce.dst_fpgas.count(k))
                    continue;
                Wire *cw = fmod->addWire(IdString("\\" + ce.pseudo_pi), 1);
                cw->port_input = true;
                cut_id_to_wire[ce.cut_id] = cw;
                bit_map[ce.canonical_bit] = SigBit(cw, 0);
                meta_cut_ins.push_back(ce.pseudo_pi);
            }

            // Handle inverted alias cut bits via local $_NOT_
            for (auto &kv : bit_to_cut) {
                SigBit sb = kv.first;
                int cid = kv.second.first;
                bool needs_inv = kv.second.second;
                if (!needs_inv || !cut_id_to_wire.count(cid) || !k_used_bits.count(sb))
                    continue;
                if (bit_map.count(sb))
                    continue;
                Wire *inv_w = fmod->addWire(NEW_ID, 1);
                Cell *not_c = fmod->addCell(NEW_ID, ID($_NOT_));
                not_c->setPort(ID::A, SigSpec(cut_id_to_wire[cid]));
                not_c->setPort(ID::Y, SigSpec(inv_w));
                bit_map[sb] = SigBit(inv_w, 0);
            }

            // (d) Create direct local DFF Q wires `__fv_ff_p<k>_<j>` (native regs for Verilator!)
            for (const auto &d : fpga_dffs[k]) {
                Wire *qw = fmod->addWire(IdString("\\" + d.local_name), 1);
                qw->set_bool_attribute(ID::keep);
                bit_map[d.orig_q] = SigBit(qw, 0);
            }

            // Helper: map any canonical SigBit to fmod SigBit (allocating internal wire for local gates)
            int local_net_idx = 0;
            auto get_local_bit = [&](SigBit sb) -> SigBit {
                if (sb.wire == nullptr)
                    return sb; // State::S0/S1/Sx/Sz
                if (bit_map.count(sb))
                    return bit_map[sb];
                Wire *w = fmod->addWire(IdString("\\__fv_n_" + std::to_string(local_net_idx++)), 1);
                bit_map[sb] = SigBit(w, 0);
                return SigBit(w, 0);
            };

            // (e) Clone all non-blackbox cells belonging to FPGA k
            std::vector<Cell*> kcells(fpga_cells[k].begin(), fpga_cells[k].end());
            std::sort(kcells.begin(), kcells.end(),
                [](const Cell *a, const Cell *b) { return a->name.str() < b->name.str(); });

            int cell_idx = 0;
            for (Cell *c : kcells) {
                Module *sub = design->module(c->type);
                if (sub != nullptr && sub->get_bool_attribute(ID::blackbox))
                    continue;
                Cell *nc = fmod->addCell(IdString("\\__fv_c_" + std::to_string(cell_idx++)), c->type);
                nc->parameters = c->parameters;
                for (auto &conn : c->connections()) {
                    SigSpec orig = sigmap(conn.second);
                    SigSpec mapped;
                    for (SigBit sb : orig) {
                        mapped.append(get_local_bit(sb));
                    }
                    nc->setPort(conn.first, mapped);
                }
            }

            // (f) Create output ports for outgoing cuts & local DFF Qs so Verilator never trims them
            for (const auto &ce : cuts) {
                if (ce.src_fpga != k)
                    continue;
                if (!bit_map.count(ce.canonical_bit))
                    continue;
                Wire *ow = fmod->addWire(IdString("\\" + ce.probe_wire), 1);
                ow->port_output = true;
                fmod->connect(SigSpec(ow), SigSpec(bit_map[ce.canonical_bit]));
            }
            // Also expose a dummy/observable output for each local DFF Q? No, Verilator --public-flat-rw
            // keeps all `/* verilator public */` or all module wires; exposing a packed port or keeping
            // DFFs ensures Verilator never optimizes away leaf DFFs with zero output fanout!
            if (!fpga_dffs[k].empty()) {
                Wire *obs = fmod->addWire(IdString("\\__fv_obs_dffs"), static_cast<int>(fpga_dffs[k].size()));
                obs->port_output = true;
                for (size_t j = 0; j < fpga_dffs[k].size(); ++j) {
                    fmod->connect(SigSpec(obs, static_cast<int>(j), 1),
                                  SigSpec(bit_map[fpga_dffs[k][j].orig_q]));
                }
            }

            fmod->fixup_ports();

            // (g) Static backward fanin check on fmod: detect `is_clock_cut` & `is_arst_cut`
            {
                SigMap fmap(fmod);
                dict<SigBit, Cell*> f_drv;
                dict<SigBit, int> f_cut_pi;
                for (auto &kv : cut_id_to_wire) {
                    f_cut_pi[fmap(SigBit(kv.second, 0))] = kv.first;
                }
                for (Cell *c : fmod->cells()) {
                    if (MultiFpgaUtil::is_comb_gate_cell(c) && c->hasPort(ID::Y)) {
                        for (SigBit sb : fmap(c->getPort(ID::Y)))
                            f_drv[sb] = c;
                    }
                }

                auto trace_pin_cuts = [&](IdString pin_id, std::set<int> &hit_cuts) {
                    std::queue<SigBit> q;
                    pool<SigBit> vis;
                    for (Cell *c : fmod->cells()) {
                        if (!MultiFpgaUtil::is_dff_cell(c) || !c->hasPort(pin_id))
                            continue;
                        for (SigBit sb : fmap(c->getPort(pin_id))) {
                            if (sb.wire != nullptr && !vis.count(sb)) {
                                vis.insert(sb);
                                q.push(sb);
                            }
                        }
                    }
                    while (!q.empty()) {
                        SigBit cur = q.front();
                        q.pop();
                        if (f_cut_pi.count(cur)) {
                            hit_cuts.insert(f_cut_pi[cur]);
                            continue;
                        }
                        if (!f_drv.count(cur))
                            continue;
                        Cell *g = f_drv[cur];
                        for (auto &conn : g->connections()) {
                            if (conn.first == ID::Y)
                                continue;
                            for (SigBit inb : fmap(conn.second)) {
                                if (inb.wire != nullptr && !vis.count(inb)) {
                                    vis.insert(inb);
                                    q.push(inb);
                                }
                            }
                        }
                    }
                };

                trace_pin_cuts(ID::C, meta_clock_cut_ids);
                trace_pin_cuts(ID::R, meta_arst_cut_ids);
                trace_pin_cuts(ID::S, meta_arst_cut_ids);

                for (int cid : meta_clock_cut_ids) {
                    cuts[cid].is_clock_cut = true;
                    if (cuts[cid].src_is_dff) {
                        log_warning("Cross-FPGA divided clock cut __fv_cut_in_%d (driven by DFF on FPGA %d) "
                                    "feeds DFF.C on FPGA %d; consider clock-tree replication.\n",
                                    cid, cuts[cid].src_fpga, k);
                    }
                }
                for (int cid : meta_arst_cut_ids) {
                    cuts[cid].is_arst_cut = true;
                }
            }

            // Write fpga_k_gtech.v (only module fmod!)
            std::string fpga_v_path = out_dir + "/fpga_" + std::to_string(k) + "_gtech.v";
            design->selection_stack.push_back(RTLIL::Selection(false));
            design->selection_stack.back().selected_modules.insert(mod_id);
            Pass::call(design, "write_verilog -noattr -selected " + fpga_v_path);
            design->selection_stack.pop_back();

            // Write fpga_k_meta.json
            std::string meta_path = out_dir + "/fpga_" + std::to_string(k) + "_meta.json";
            std::ofstream mf(meta_path);
            mf << "{\n";
            mf << "  \"fpga_id\": " << k << ",\n";
            mf << "  \"module_name\": \"" << MultiFpgaUtil::escape_json(mod_name) << "\",\n";
            mf << "  \"netlist_file\": \"fpga_" << k << "_gtech.v\",\n";
            mf << "  \"top_pis\": [";
            for (size_t i = 0; i < meta_top_pis.size(); ++i) {
                if (i > 0) mf << ", ";
                mf << "{\"name\": \"" << MultiFpgaUtil::escape_json(meta_top_pis[i].first)
                   << "\", \"width\": " << meta_top_pis[i].second << "}";
            }
            mf << "],\n";
            mf << "  \"bb_pis\": [";
            for (size_t i = 0; i < meta_bb_pis.size(); ++i) {
                if (i > 0) mf << ", ";
                mf << "{\"name\": \"" << MultiFpgaUtil::escape_json(meta_bb_pis[i].first)
                   << "\", \"width\": " << meta_bb_pis[i].second << "}";
            }
            mf << "],\n";
            mf << "  \"cut_ins\": [";
            for (size_t i = 0; i < meta_cut_ins.size(); ++i) {
                if (i > 0) mf << ", ";
                mf << "\"" << meta_cut_ins[i] << "\"";
            }
            mf << "],\n";
            mf << "  \"clock_cuts\": [";
            {
                size_t ci = 0;
                for (int cid : meta_clock_cut_ids) {
                    if (ci++ > 0) mf << ", ";
                    mf << "\"__fv_cut_in_" << cid << "\"";
                }
            }
            mf << "],\n";
            mf << "  \"arst_cuts\": [";
            {
                size_t ai = 0;
                for (int cid : meta_arst_cut_ids) {
                    if (ai++ > 0) mf << ", ";
                    mf << "\"__fv_cut_in_" << cid << "\"";
                }
            }
            mf << "],\n";
            mf << "  \"local_dffs\": [";
            for (size_t i = 0; i < fpga_dffs[k].size(); ++i) {
                if (i > 0) mf << ", ";
                mf << "{\"name\": \"" << fpga_dffs[k][i].local_name
                   << "\", \"width\": 1, \"fv_reg_id\": \""
                   << MultiFpgaUtil::escape_json(fpga_dffs[k][i].fv_reg_id) << "\"}";
            }
            mf << "]\n";
            mf << "}\n";
            mf.close();

            log("  FPGA %d (%s): cells=%zu, dffs=%zu, top_pis=%zu, bb_pis=%zu, cut_ins=%zu (clock_cuts=%zu)\n",
                k, mod_name.c_str(), fpga_cells[k].size(), fpga_dffs[k].size(),
                meta_top_pis.size(), meta_bb_pis.size(), meta_cut_ins.size(), meta_clock_cut_ids.size());

            // Remove temporary fpga module so design stays clean
            design->remove(fmod);
        }

        // 8. Write cut_table.json (including blackbox probes & top PIs for trace_splitter)
        {
            std::string cut_path = out_dir + "/cut_table.json";
            std::ofstream cf(cut_path);
            cf << "{\n";
            cf << "  \"num_fpgas\": " << num_fpgas << ",\n";
            cf << "  \"top_module\": \"" << MultiFpgaUtil::escape_json(top_base) << "\",\n";
            cf << "  \"replicated_clock_gates\": " << replicated_clock_gates << ",\n";

            // Top PIs
            cf << "  \"top_pis\": [";
            {
                std::vector<Wire*> top_in_wires;
                for (Wire *w : top->wires()) {
                    if (w->port_input)
                        top_in_wires.push_back(w);
                }
                std::sort(top_in_wires.begin(), top_in_wires.end(),
                    [](const Wire *a, const Wire *b) { return a->name.str() < b->name.str(); });
                for (size_t i = 0; i < top_in_wires.size(); ++i) {
                    if (i > 0) cf << ", ";
                    cf << "{\"name\": \"" << MultiFpgaUtil::escape_json(MultiFpgaUtil::strip_bs(top_in_wires[i]->name.str()))
                       << "\", \"width\": " << top_in_wires[i]->width
                       << ", \"lsb\": " << top_in_wires[i]->start_offset << "}";
                }
            }
            cf << "],\n";

            // Blackbox probes
            cf << "  \"bb_outputs\": [\n";
            for (size_t i = 0; i < bb_outputs.size(); ++i) {
                const auto &bb = bb_outputs[i];
                if (i > 0) cf << ",\n";
                cf << "    {\"pseudo_name\": \"" << MultiFpgaUtil::escape_json(bb.pseudo_name)
                   << "\", \"probe_wire\": \"" << MultiFpgaUtil::escape_json(bb.probe_wire)
                   << "\", \"probe_path\": \"" << MultiFpgaUtil::escape_json(bb.bb_inst_vcd + "." + bb.bb_port)
                   << "\", \"owner_fpga\": " << bb.owner_fpga
                   << ", \"width\": " << bb.width
                   << ", \"lsb\": " << bb.start_offset << "}";
            }
            cf << "\n  ],\n";

            // Cuts
            cf << "  \"cuts\": [\n";
            for (size_t i = 0; i < cuts.size(); ++i) {
                const auto &ce = cuts[i];
                if (i > 0) cf << ",\n";
                cf << "    {\"cut_id\": " << ce.cut_id
                   << ", \"probe_wire\": \"" << ce.probe_wire << "\""
                   << ", \"pseudo_pi\": \"" << ce.pseudo_pi << "\""
                   << ", \"src_fpga\": " << ce.src_fpga
                   << ", \"src_is_dff\": " << (ce.src_is_dff ? "true" : "false")
                   << ", \"dst_fpgas\": [";
                size_t di = 0;
                for (int d : ce.dst_fpgas) {
                    if (di++ > 0) cf << ", ";
                    cf << d;
                }
                cf << "], \"is_clock_cut\": " << (ce.is_clock_cut ? "true" : "false")
                   << ", \"is_arst_cut\": " << (ce.is_arst_cut ? "true" : "false") << "}";
            }
            cf << "\n  ]\n";
            cf << "}\n";
            cf.close();
        }

        // 9. Write reg_placement_map.json (M_synth_reg ∘ M_part_reg)
        {
            std::map<std::string, std::tuple<int, std::string, int, bool>> reg_map;
            for (int k = 0; k < num_fpgas; ++k) {
                for (const auto &d : fpga_dffs[k]) {
                    if (d.fv_reg_id.empty())
                        continue;
                    if (reg_map.find(d.fv_reg_id) == reg_map.end()) {
                        reg_map[d.fv_reg_id] = std::make_tuple(k, d.local_name, 0, false);
                    }
                }
            }

            std::string rmap_path = out_dir + "/reg_placement_map.json";
            std::ofstream rf(rmap_path);
            rf << "{\n";
            rf << "  \"num_fpgas\": " << num_fpgas << ",\n";
            rf << "  \"registers\": {\n";
            size_t ri = 0;
            for (const auto &kv : reg_map) {
                if (ri++ > 0) rf << ",\n";
                rf << "    \"" << MultiFpgaUtil::escape_json(kv.first) << "\": {"
                   << "\"source\": \"fpga\""
                   << ", \"fpga_id\": " << std::get<0>(kv.second)
                   << ", \"local_dff\": \"" << std::get<1>(kv.second) << "\""
                   << ", \"local_bit\": " << std::get<2>(kv.second)
                   << ", \"inv\": " << (std::get<3>(kv.second) ? "true" : "false")
                   << "}";
            }
            rf << "\n  }\n";
            rf << "}\n";
            rf.close();
            log("Wrote reg_placement_map.json (%zu register bit entries) and cut_table.json (%zu canonical cuts)\n",
                reg_map.size(), cuts.size());
        }
    }
} PartitionSplitPass;

PRIVATE_NAMESPACE_END
