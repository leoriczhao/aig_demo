/* fullvision_demo: Stage 2 Multi-FPGA Hierarchical Module-AIG Waveform Completion
 *
 * Permission is hereby granted, free of charge, to any person
 * obtaining a copy of this software and associated documentation
 * files (the "Software"), to deal in the Software without
 * restriction, including without limitation the rights to use,
 * copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following
 * conditions:
 *
 * The above copyright notice and this permission notice shall be
 * included in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES
 * OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 * NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT
 * HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
 * WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */

/*!
  \file multi_fpga_main.cpp
  \brief Multi-FPGA Stage 2 waveform completion using Elab per-module AIGs,
         Tarjan SCC fixed-point scheduling, 64-bit word-parallel evaluation,
         and window-parallel VCD emission + ordered merge.
*/

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <queue>
#include <sstream>
#include <stack>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <nlohmann/json.hpp>

#include "fvstate.hpp"
#include "word_aig_simulator.hpp"

namespace fs = std::filesystem;

namespace
{

struct PiEntry
{
  uint32_t aig_node = 0;
  std::string kind; // top_input_port, mod_input_port, reg_output, blackbox_output, submod_output
  std::string name;
  int bit = 0;
  std::string fv_reg_id;
  std::string source_inst;
  std::string source_port;
  std::string probe_path;
};

struct SigBitRef
{
  int bit = 0;
  uint32_t aig_node = 0;
  bool inv = false;
};

struct ModSignalDecl
{
  std::string local_name;
  std::string vcd_name;
  int width = 1;
  int lsb = 0;
  std::vector<SigBitRef> bits;
};

struct PortBindingBit
{
  int bit = 0;
  uint32_t parent_aig_node = 0;
  bool parent_inv = false;
};

struct PortBinding
{
  std::string child_inst;
  std::string dir; // "in" or "out"
  std::string child_port;
  std::vector<PortBindingBit> bits;
};

struct ModuleContext
{
  uint32_t id = 0;
  std::string hier_path;
  std::string vcd_prefix;
  std::string module_name;
  std::string aiger_path;
  bool active = false;

  std::vector<PiEntry> pis;
  std::vector<ModSignalDecl> signals;
  std::unordered_map<std::string, std::unordered_map<int, SigBitRef>> port_outputs;
  std::unordered_map<std::string, std::unordered_map<int, uint32_t>> mod_in_pi_node;
  std::vector<PortBinding> port_bindings;

  fullvision::WordAIGGraph graph;
};

struct BitTransfer
{
  uint32_t src_ctx = 0;
  uint32_t src_node = 0;
  bool src_inv = false;
  uint32_t dst_ctx = 0;
  uint32_t dst_pi_node = 0;
};

struct SccGroup
{
  std::vector<uint32_t> members;
  bool is_cyclic = false;
};

struct RegPlacement
{
  std::string source; // "fpga", "constant", "optimized"
  uint32_t fpga_id = 0;
  std::string local_dff;
  uint32_t local_bit = 0;
  bool inv = false;
  bool const_val = false;
};

struct OutputSignalSpec
{
  uint32_t ctx_id = 0;
  uint32_t sig_idx = 0;
  std::string vcd_name;
  int width = 1;
  std::string vcd_id;
};

struct ScopeNode
{
  std::vector<std::pair<std::string, const OutputSignalSpec*>> vars;
  std::map<std::string, ScopeNode> children;
};

void insert_signal_into_tree( ScopeNode& root, const OutputSignalSpec& spec )
{
  ScopeNode* cur = &root;
  size_t pos = 0;
  while ( true )
  {
    const size_t dot = spec.vcd_name.find( '.', pos );
    if ( dot == std::string::npos )
    {
      cur->vars.emplace_back( spec.vcd_name.substr( pos ), &spec );
      break;
    }
    const std::string seg = spec.vcd_name.substr( pos, dot - pos );
    if ( !seg.empty() )
    {
      cur = &cur->children[seg];
    }
    pos = dot + 1;
  }
}

void write_scope_tree( std::ofstream& out, const std::string& name, const ScopeNode& node )
{
  out << "$scope module " << name << " $end\n";
  for ( const auto& kv : node.vars )
  {
    out << "$var wire " << kv.second->width << " " << kv.second->vcd_id << " " << kv.first << " $end\n";
  }
  for ( const auto& child : node.children )
  {
    write_scope_tree( out, child.first, child.second );
  }
  out << "$upscope $end\n";
}

std::unordered_set<std::string> parse_csv( const std::string& csv )
{
  std::unordered_set<std::string> out;
  std::istringstream iss( csv );
  std::string item;
  while ( std::getline( iss, item, ',' ) )
  {
    const size_t s = item.find_first_not_of( " \t\r\n" );
    if ( s == std::string::npos )
    {
      continue;
    }
    const size_t e = item.find_last_not_of( " \t\r\n" );
    out.insert( item.substr( s, e - s + 1 ) );
  }
  return out;
}

std::string make_vcd_id( size_t index )
{
  constexpr size_t BASE = 94;
  std::string id;
  size_t n = index;
  do
  {
    id.push_back( static_cast<char>( '!' + ( n % BASE ) ) );
    n = n / BASE;
    if ( n == 0 )
    {
      break;
    }
    --n;
  } while ( true );
  return id;
}

void print_usage( const char* prog )
{
  std::cout << "Usage: " << prog
            << " --signal-map <signal_map.json> --reg-map <reg_placement_map.json>"
            << " --fvstate-dir <dir> --num-fpgas <N> --num-windows <M> --output <merged.vcd>"
            << " [--modules <m1,m2>] [--signals <s1,s2>] [--scope <dut>] [--timescale <1ps>] [--threads <T>]\n";
}

} /* namespace */

int main( int argc, char* argv[] )
{
  std::string signal_map_path;
  std::string reg_map_path;
  std::string fvstate_dir;
  uint32_t num_fpgas = 0;
  uint32_t num_windows = 0;
  std::string output_vcd;
  std::string modules_csv;
  std::string signals_csv;
  std::string scope_name = "dut";
  std::string timescale = "1ps";
  unsigned int requested_threads = 0;

  for ( int i = 1; i < argc; ++i )
  {
    const std::string arg = argv[i];
    if ( arg == "-h" || arg == "--help" )
    {
      print_usage( argv[0] );
      return 0;
    }
    else if ( arg == "--signal-map" && i + 1 < argc )
    {
      signal_map_path = argv[++i];
    }
    else if ( arg == "--reg-map" && i + 1 < argc )
    {
      reg_map_path = argv[++i];
    }
    else if ( arg == "--fvstate-dir" && i + 1 < argc )
    {
      fvstate_dir = argv[++i];
    }
    else if ( arg == "--num-fpgas" && i + 1 < argc )
    {
      num_fpgas = static_cast<uint32_t>( std::stoul( argv[++i] ) );
    }
    else if ( arg == "--num-windows" && i + 1 < argc )
    {
      num_windows = static_cast<uint32_t>( std::stoul( argv[++i] ) );
    }
    else if ( arg == "--output" && i + 1 < argc )
    {
      output_vcd = argv[++i];
    }
    else if ( arg == "--modules" && i + 1 < argc )
    {
      modules_csv = argv[++i];
    }
    else if ( arg == "--signals" && i + 1 < argc )
    {
      signals_csv = argv[++i];
    }
    else if ( arg == "--scope" && i + 1 < argc )
    {
      scope_name = argv[++i];
    }
    else if ( arg == "--timescale" && i + 1 < argc )
    {
      timescale = argv[++i];
    }
    else if ( arg == "--threads" && i + 1 < argc )
    {
      requested_threads = static_cast<unsigned int>( std::stoul( argv[++i] ) );
    }
    else
    {
      std::cerr << "Error: unknown or incomplete option: " << arg << "\n";
      print_usage( argv[0] );
      return 1;
    }
  }

  if ( signal_map_path.empty() || reg_map_path.empty() || fvstate_dir.empty() ||
       num_fpgas == 0 || num_windows == 0 || output_vcd.empty() )
  {
    std::cerr << "Error: missing required arguments\n";
    print_usage( argv[0] );
    return 1;
  }

  const auto t_start = std::chrono::steady_clock::now();

  // 1. Load signal_map.json
  nlohmann::json smap_json;
  {
    std::ifstream in( signal_map_path );
    if ( !in.is_open() )
    {
      std::cerr << "Error: cannot open signal_map.json: " << signal_map_path << "\n";
      return 1;
    }
    in >> smap_json;
  }

  const fs::path elab_dir = fs::path( signal_map_path ).parent_path();
  std::vector<ModuleContext> contexts;
  std::unordered_map<std::string, uint32_t> hier_to_ctx;

  for ( const auto& cj : smap_json.at( "contexts" ) )
  {
    ModuleContext ctx;
    ctx.id = static_cast<uint32_t>( contexts.size() );
    ctx.hier_path = cj.at( "hier_path" ).get<std::string>();
    ctx.vcd_prefix = cj.value( "vcd_prefix", "" );
    ctx.module_name = cj.value( "module_name", "" );
    ctx.aiger_path = ( elab_dir / cj.at( "aiger_file" ).get<std::string>() ).string();

    if ( cj.contains( "pis" ) && cj["pis"].is_array() )
    {
      for ( const auto& pj : cj["pis"] )
      {
        PiEntry p;
        p.aig_node = pj.value( "aig_node", 0u );
        p.kind = pj.value( "kind", "input_port" );
        p.name = pj.value( "name", "" );
        p.bit = pj.value( "bit", 0 );
        p.fv_reg_id = pj.value( "fv_reg_id", "" );
        p.source_inst = pj.value( "source_inst", "" );
        p.source_port = pj.value( "source_port", "" );
        p.probe_path = pj.value( "probe_path", "" );

        // Fallback compatibility for legacy `elab` JSON that labels non-root ports as "input_port"
        if ( p.kind == "input_port" )
        {
          p.kind = ( ctx.id == 0 ) ? "top_input_port" : "mod_input_port";
        }
        if ( p.kind == "mod_input_port" )
        {
          ctx.mod_in_pi_node[p.name][p.bit] = p.aig_node;
        }
        ctx.pis.push_back( std::move( p ) );
      }
    }

    if ( cj.contains( "signals" ) && cj["signals"].is_object() )
    {
      for ( const auto& kv : cj["signals"].items() )
      {
        ModSignalDecl sd;
        sd.local_name = kv.key();
        sd.vcd_name = ctx.vcd_prefix + sd.local_name;
        sd.width = kv.value().value( "width", 1 );
        sd.lsb = kv.value().value( "lsb", 0 );
        if ( kv.value().contains( "bits" ) && kv.value()["bits"].is_array() )
        {
          for ( const auto& bj : kv.value()["bits"] )
          {
            SigBitRef br;
            br.bit = bj.value( "bit", 0 );
            br.aig_node = bj.value( "aig_node", 0u );
            br.inv = bj.value( "inv", false );
            sd.bits.push_back( br );
          }
        }
        ctx.signals.push_back( std::move( sd ) );
      }
      std::sort( ctx.signals.begin(), ctx.signals.end(),
                 []( const ModSignalDecl& a, const ModSignalDecl& b ) {
                   return a.local_name < b.local_name;
                 } );
    }

    if ( cj.contains( "port_outputs" ) && cj["port_outputs"].is_object() )
    {
      for ( const auto& kv : cj["port_outputs"].items() )
      {
        auto& bmap = ctx.port_outputs[kv.key()];
        for ( const auto& bj : kv.value() )
        {
          SigBitRef br;
          br.bit = bj.value( "bit", 0 );
          br.aig_node = bj.value( "aig_node", 0u );
          br.inv = bj.value( "inv", false );
          bmap[br.bit] = br;
        }
      }
    }

    if ( cj.contains( "port_bindings" ) && cj["port_bindings"].is_array() )
    {
      for ( const auto& pbj : cj["port_bindings"] )
      {
        PortBinding pb;
        pb.child_inst = pbj.at( "child_inst" ).get<std::string>();
        pb.dir = pbj.at( "dir" ).get<std::string>();
        pb.child_port = pbj.at( "child_port" ).get<std::string>();
        for ( const auto& bj : pbj.at( "bits" ) )
        {
          PortBindingBit bb;
          bb.bit = bj.value( "bit", 0 );
          bb.parent_aig_node = bj.value( "parent_aig_node", 0u );
          bb.parent_inv = bj.value( "parent_inv", false );
          pb.bits.push_back( bb );
        }
        ctx.port_bindings.push_back( std::move( pb ) );
      }
    }

    hier_to_ctx[ctx.hier_path] = ctx.id;
    contexts.push_back( std::move( ctx ) );
  }

  // 2. Load reg_placement_map.json
  std::unordered_map<std::string, RegPlacement> reg_placement_map;
  {
    std::ifstream in( reg_map_path );
    if ( !in.is_open() )
    {
      std::cerr << "Error: cannot open reg_placement_map.json: " << reg_map_path << "\n";
      return 1;
    }
    nlohmann::json rjson;
    in >> rjson;
    if ( rjson.contains( "registers" ) && rjson["registers"].is_object() )
    {
      for ( const auto& kv : rjson["registers"].items() )
      {
        RegPlacement rp;
        const auto& v = kv.value();
        rp.source = v.value( "source", "fpga" );
        rp.fpga_id = v.value( "fpga_id", 0u );
        rp.local_dff = v.value( "local_dff", "" );
        rp.local_bit = v.value( "local_bit", 0u );
        rp.inv = v.value( "inv", false );
        rp.const_val = ( v.value( "value", "0" ) == "1" );
        reg_placement_map[kv.key()] = std::move( rp );
      }
    }
  }

  // 3. Build instance port dependency graph (and reclassify any legacy submod_output PIs)
  const uint32_t num_ctxs = static_cast<uint32_t>( contexts.size() );
  std::vector<std::vector<uint32_t>> adj_out( num_ctxs );
  std::vector<std::vector<uint32_t>> adj_in( num_ctxs );
  std::vector<std::vector<BitTransfer>> incoming_transfers( num_ctxs );
  std::vector<std::unordered_set<uint32_t>> bound_parent_pi_nodes( num_ctxs );

  auto add_edge = [&]( uint32_t u, uint32_t v ) {
    if ( std::find( adj_out[u].begin(), adj_out[u].end(), v ) == adj_out[u].end() )
    {
      adj_out[u].push_back( v );
      adj_in[v].push_back( u );
    }
  };

  for ( uint32_t p_id = 0; p_id < num_ctxs; ++p_id )
  {
    const auto& pctx = contexts[p_id];
    for ( const auto& pb : pctx.port_bindings )
    {
      auto cit = hier_to_ctx.find( pb.child_inst );
      if ( cit == hier_to_ctx.end() )
      {
        continue;
      }
      const uint32_t c_id = cit->second;
      const auto& cctx = contexts[c_id];

      if ( pb.dir == "in" )
      {
        auto pit = cctx.mod_in_pi_node.find( pb.child_port );
        if ( pit == cctx.mod_in_pi_node.end() )
        {
          continue;
        }
        bool any_tx = false;
        for ( const auto& bb : pb.bits )
        {
          auto bit_it = pit->second.find( bb.bit );
          if ( bit_it == pit->second.end() )
          {
            continue;
          }
          incoming_transfers[c_id].push_back(
              BitTransfer{ p_id, bb.parent_aig_node, bb.parent_inv, c_id, bit_it->second } );
          any_tx = true;
        }
        if ( any_tx )
        {
          add_edge( p_id, c_id );
        }
      }
      else if ( pb.dir == "out" )
      {
        auto oit = cctx.port_outputs.find( pb.child_port );
        if ( oit == cctx.port_outputs.end() )
        {
          continue;
        }
        bool any_tx = false;
        for ( const auto& bb : pb.bits )
        {
          auto bit_it = oit->second.find( bb.bit );
          if ( bit_it == oit->second.end() )
          {
            continue;
          }
          incoming_transfers[p_id].push_back(
              BitTransfer{ c_id, bit_it->second.aig_node, bit_it->second.inv, p_id, bb.parent_aig_node } );
          bound_parent_pi_nodes[p_id].insert( bb.parent_aig_node );
          any_tx = true;
        }
        if ( any_tx )
        {
          add_edge( c_id, p_id );
        }
      }
    }
  }

  // Fallback reclassification: any parent PI driven by port_bindings(out) is guaranteed submod_output
  for ( uint32_t cid = 0; cid < num_ctxs; ++cid )
  {
    for ( auto& p : contexts[cid].pis )
    {
      if ( bound_parent_pi_nodes[cid].count( p.aig_node ) > 0 )
      {
        p.kind = "submod_output";
      }
    }
  }

  // 4. On-demand module / signal filtering + reverse reachability pruning
  const auto filter_modules = parse_csv( modules_csv );
  const auto filter_signals = parse_csv( signals_csv );
  const bool has_filter = !filter_modules.empty() || !filter_signals.empty();

  std::vector<OutputSignalSpec> output_specs;
  std::queue<uint32_t> rev_q;

  for ( uint32_t cid = 0; cid < num_ctxs; ++cid )
  {
    const auto& ctx = contexts[cid];
    bool mod_matched = filter_modules.empty();
    if ( !filter_modules.empty() )
    {
      const std::string inst_rel = ctx.vcd_prefix.empty()
          ? ctx.hier_path
          : ctx.vcd_prefix.substr( 0, ctx.vcd_prefix.size() - 1 );
      if ( filter_modules.count( ctx.hier_path ) || filter_modules.count( inst_rel ) ||
           filter_modules.count( ctx.module_name ) )
      {
        mod_matched = true;
      }
    }

    for ( uint32_t si = 0; si < ctx.signals.size(); ++si )
    {
      const auto& sd = ctx.signals[si];
      bool keep = true;
      if ( has_filter )
      {
        const bool sig_match = !filter_signals.empty() &&
            ( filter_signals.count( sd.vcd_name ) > 0 || filter_signals.count( sd.local_name ) > 0 );
        if ( !filter_signals.empty() && !filter_modules.empty() )
        {
          keep = mod_matched || sig_match;
        }
        else if ( !filter_signals.empty() )
        {
          keep = sig_match;
        }
        else
        {
          keep = mod_matched;
        }
      }
      if ( keep )
      {
        OutputSignalSpec os;
        os.ctx_id = cid;
        os.sig_idx = si;
        os.vcd_name = sd.vcd_name;
        os.width = std::max( 1, sd.width );
        output_specs.push_back( std::move( os ) );
        if ( !contexts[cid].active )
        {
          contexts[cid].active = true;
          rev_q.push( cid );
        }
      }
    }
  }

  // Reverse BFS: activate all upstream contexts driving active contexts
  while ( !rev_q.empty() )
  {
    const uint32_t v = rev_q.front();
    rev_q.pop();
    for ( uint32_t u : adj_in[v] )
    {
      if ( !contexts[u].active )
      {
        contexts[u].active = true;
        rev_q.push( u );
      }
    }
  }

  // Load AIGER graphs ONLY for active contexts
  uint32_t active_count = 0;
  for ( auto& ctx : contexts )
  {
    if ( !ctx.active )
    {
      continue;
    }
    if ( !ctx.graph.load_aag( ctx.aiger_path ) )
    {
      return 1;
    }
    ++active_count;
  }

  // 5. Tarjan SCC decomposition on active subgraph -> topological evaluation order
  std::vector<int> disc( num_ctxs, -1 );
  std::vector<int> low( num_ctxs, -1 );
  std::vector<uint8_t> on_stack( num_ctxs, 0 );
  std::stack<uint32_t> tarjan_st;
  int tarjan_timer = 0;
  std::vector<SccGroup> scc_rev_topo;

  std::function<void( uint32_t )> dfs_tarjan = [&]( uint32_t u ) {
    disc[u] = low[u] = tarjan_timer++;
    tarjan_st.push( u );
    on_stack[u] = 1;

    for ( uint32_t v : adj_out[u] )
    {
      if ( !contexts[v].active )
      {
        continue;
      }
      if ( disc[v] == -1 )
      {
        dfs_tarjan( v );
        low[u] = std::min( low[u], low[v] );
      }
      else if ( on_stack[v] )
      {
        low[u] = std::min( low[u], disc[v] );
      }
    }

    if ( low[u] == disc[u] )
    {
      SccGroup grp;
      while ( true )
      {
        const uint32_t w = tarjan_st.top();
        tarjan_st.pop();
        on_stack[w] = 0;
        grp.members.push_back( w );
        if ( w == u )
        {
          break;
        }
      }
      std::sort( grp.members.begin(), grp.members.end() );
      grp.is_cyclic = ( grp.members.size() > 1 );
      if ( !grp.is_cyclic && grp.members.size() == 1 )
      {
        const uint32_t m = grp.members[0];
        if ( std::find( adj_out[m].begin(), adj_out[m].end(), m ) != adj_out[m].end() )
        {
          grp.is_cyclic = true;
        }
      }
      scc_rev_topo.push_back( std::move( grp ) );
    }
  };

  for ( uint32_t u = 0; u < num_ctxs; ++u )
  {
    if ( contexts[u].active && disc[u] == -1 )
    {
      dfs_tarjan( u );
    }
  }

  // Tarjan produces SCCs in reverse topological order (sinks first); reverse for source-first order!
  std::vector<SccGroup> schedule( scc_rev_topo.rbegin(), scc_rev_topo.rend() );
  uint32_t cyclic_sccs = 0;
  for ( const auto& g : schedule )
  {
    if ( g.is_cyclic )
    {
      ++cyclic_sccs;
    }
  }

  // 6. Assign deterministic VCD IDs and emit global VCD Header
  std::sort( output_specs.begin(), output_specs.end(),
             []( const OutputSignalSpec& a, const OutputSignalSpec& b ) {
               return a.vcd_name < b.vcd_name;
             } );
  for ( size_t i = 0; i < output_specs.size(); ++i )
  {
    output_specs[i].vcd_id = make_vcd_id( i );
  }

  const fs::path out_path( output_vcd );
  if ( out_path.has_parent_path() )
  {
    fs::create_directories( out_path.parent_path() );
  }
  const std::string header_tmp = output_vcd + ".header.tmp";
  {
    std::ofstream hout( header_tmp );
    if ( !hout.is_open() )
    {
      std::cerr << "Error: cannot open VCD header temp file: " << header_tmp << "\n";
      return 1;
    }
    std::time_t now = std::time( nullptr );
    char time_buf[64] = { 0 };
    if ( std::tm* local_tm = std::localtime( &now ) )
    {
      std::strftime( time_buf, sizeof( time_buf ), "%a %b %d %H:%M:%S %Y", local_tm );
    }
    hout << "$date\n   " << time_buf << "\n$end\n";
    hout << "$version\n   FullVision Multi-FPGA Stage 2 (Word-Parallel Module AIG)\n$end\n";
    hout << "$timescale " << timescale << " $end\n";

    ScopeNode root;
    for ( const auto& os : output_specs )
    {
      insert_signal_into_tree( root, os );
    }
    write_scope_tree( hout, scope_name, root );
    hout << "$enddefinitions $end\n";
    hout.close();
  }

  // 7. Window-parallel Stage 2 execution across worker threads
  const unsigned int hw_threads = std::max( 1u, std::thread::hardware_concurrency() );
  const unsigned int num_threads = std::min<unsigned int>(
      num_windows,
      ( requested_threads > 0 ) ? requested_threads : hw_threads );

  std::atomic<uint32_t> next_win{ 0 };
  std::atomic<bool> had_error{ false };
  std::atomic<uint64_t> total_frames_done{ 0 };
  std::atomic<uint64_t> total_scc_iters{ 0 };

  auto worker = [&]() {
    std::vector<fullvision::WordAIGState> states( num_ctxs );
    for ( uint32_t cid = 0; cid < num_ctxs; ++cid )
    {
      if ( contexts[cid].active )
      {
        states[cid].init( contexts[cid].graph );
      }
    }

    struct FeedRef
    {
      uint32_t ctx_id = 0;
      uint32_t aig_node = 0;
      uint32_t src_idx = 0; // fpga_id (or 0 for fvpi)
      uint32_t bit_lane = 0;
      bool inv = false;
      bool is_const = false;
      bool const_val = false;
    };

    while ( true )
    {
      const uint32_t w_idx = next_win.fetch_add( 1 );
      if ( w_idx >= num_windows )
      {
        break;
      }

      try
      {
        // Load global PI/BB file + N per-FPGA fvstate files for this window
        fullvision::FvStateFile fvpi;
        const std::string fvpi_path = fvstate_dir + "/global_pi_bb_win_" + std::to_string( w_idx ) + ".fvpi";
        if ( !fvpi.read( fvpi_path ) )
        {
          std::cerr << "Error: cannot read fvpi file: " << fvpi_path << "\n";
          had_error.store( true );
          return;
        }

        std::vector<fullvision::FvStateFile> fvstates( num_fpgas );
        for ( uint32_t k = 0; k < num_fpgas; ++k )
        {
          const std::string spath = fvstate_dir + "/state_fpga_" + std::to_string( k ) +
              "_win_" + std::to_string( w_idx ) + ".fvstate";
          if ( !fvstates[k].read( spath ) )
          {
            std::cerr << "Error: cannot read fvstate file: " << spath << "\n";
            had_error.store( true );
            return;
          }
          if ( fvstates[k].num_frames != fvpi.num_frames )
          {
            std::cerr << "Error: frame count mismatch in window " << w_idx
                      << " (fvpi=" << fvpi.num_frames << ", fpga_" << k << "=" << fvstates[k].num_frames << ")\n";
            had_error.store( true );
            return;
          }
        }

        // Bind reg_output, top_input_port, and blackbox_output PIs for active contexts
        std::vector<FeedRef> reg_feeds;
        std::vector<FeedRef> pi_feeds;
        for ( uint32_t cid = 0; cid < num_ctxs; ++cid )
        {
          if ( !contexts[cid].active )
          {
            continue;
          }
          for ( const auto& p : contexts[cid].pis )
          {
            if ( p.kind == "reg_output" )
            {
              auto rit = reg_placement_map.find( p.fv_reg_id );
              if ( rit == reg_placement_map.end() )
              {
                FeedRef fr{ cid, p.aig_node, 0, 0, false, true, false };
                reg_feeds.push_back( fr );
                continue;
              }
              const auto& rp = rit->second;
              if ( rp.source == "constant" )
              {
                reg_feeds.push_back( FeedRef{ cid, p.aig_node, 0, 0, false, true, rp.const_val } );
              }
              else if ( rp.source == "fpga" && rp.fpga_id < num_fpgas )
              {
                const auto& st = fvstates[rp.fpga_id];
                auto sit = st.name_to_index.find( rp.local_dff );
                if ( sit != st.name_to_index.end() )
                {
                  const uint32_t lane = st.signals[sit->second].bit_offset + rp.local_bit;
                  reg_feeds.push_back( FeedRef{ cid, p.aig_node, rp.fpga_id, lane, rp.inv, false, false } );
                }
              }
            }
            else if ( p.kind == "top_input_port" )
            {
              const std::string key = "top_pi:" + p.name;
              auto sit = fvpi.name_to_index.find( key );
              if ( sit != fvpi.name_to_index.end() )
              {
                const uint32_t lane = fvpi.signals[sit->second].bit_offset + static_cast<uint32_t>( p.bit );
                pi_feeds.push_back( FeedRef{ cid, p.aig_node, 0, lane, false, false, false } );
              }
            }
            else if ( p.kind == "blackbox_output" )
            {
              const std::string key = "bb:" + p.probe_path;
              auto sit = fvpi.name_to_index.find( key );
              if ( sit != fvpi.name_to_index.end() )
              {
                const uint32_t lane = fvpi.signals[sit->second].bit_offset + static_cast<uint32_t>( p.bit );
                pi_feeds.push_back( FeedRef{ cid, p.aig_node, 0, lane, false, false, false } );
              }
            }
          }
        }

        const std::string win_vcd_path = output_vcd + ".win_" + std::to_string( w_idx ) + ".tmp";
        std::ofstream wout( win_vcd_path );
        if ( !wout.is_open() )
        {
          std::cerr << "Error: cannot open window VCD temp file: " << win_vcd_path << "\n";
          had_error.store( true );
          return;
        }

        std::vector<std::string> prev_vals( output_specs.size() );
        const uint32_t num_frames = fvpi.num_frames;
        const uint32_t num_blocks = fvpi.num_blocks();

        for ( uint32_t blk = 0; blk < num_blocks; ++blk )
        {
          const uint32_t f_start = blk * 64u;
          const uint32_t f_count = std::min<uint32_t>( 64u, num_frames - f_start );
          const uint64_t valid_mask = ( f_count == 64u ) ? ~0ULL : ( ( 1ULL << f_count ) - 1ULL );

          for ( uint32_t cid = 0; cid < num_ctxs; ++cid )
          {
            if ( contexts[cid].active )
            {
              states[cid].clear_inputs( contexts[cid].graph );
            }
          }

          // Scatter-fill reg_output words
          for ( const auto& fr : reg_feeds )
          {
            uint64_t word = fr.is_const
                ? ( fr.const_val ? ~0ULL : 0ULL )
                : fvstates[fr.src_idx].bit_lane( blk, fr.bit_lane );
            if ( fr.inv )
            {
              word = ~word;
            }
            states[fr.ctx_id].set_node_word( fr.aig_node, word & valid_mask );
          }

          // Scatter-fill global top_input_port & blackbox_output words
          for ( const auto& fr : pi_feeds )
          {
            const uint64_t word = fvpi.bit_lane( blk, fr.bit_lane ) & valid_mask;
            states[fr.ctx_id].set_node_word( fr.aig_node, word );
          }

          // Evaluate active module AIGs in Tarjan SCC topological order
          auto propagate_into = [&]( uint32_t dst_ctx ) -> uint64_t {
            uint64_t diff = 0ULL;
            for ( const auto& tx : incoming_transfers[dst_ctx] )
            {
              if ( !contexts[tx.src_ctx].active )
              {
                continue;
              }
              const uint64_t new_w = states[tx.src_ctx].get_node_word( tx.src_node, tx.src_inv ) & valid_mask;
              const uint64_t old_w = states[dst_ctx].get_node_word( tx.dst_pi_node, false ) & valid_mask;
              diff |= ( new_w ^ old_w );
              states[dst_ctx].set_node_word( tx.dst_pi_node, new_w );
            }
            return diff;
          };

          for ( const auto& scc : schedule )
          {
            if ( !scc.is_cyclic )
            {
              const uint32_t c = scc.members[0];
              propagate_into( c );
              states[c].evaluate( contexts[c].graph );
            }
            else
            {
              const int max_iters = static_cast<int>( scc.members.size() ) * 4 + 4;
              bool converged = false;
              for ( int iter = 0; iter < max_iters; ++iter )
              {
                uint64_t diff_acc = 0ULL;
                for ( uint32_t c : scc.members )
                {
                  diff_acc |= propagate_into( c );
                  states[c].evaluate( contexts[c].graph );
                }
                total_scc_iters.fetch_add( 1 );
                if ( iter > 0 && diff_acc == 0ULL )
                {
                  converged = true;
                  break;
                }
              }
              if ( !converged )
              {
                throw std::runtime_error( "Cyclic module SCC did not converge within max_iters" );
              }
            }
          }

          // Emit VCD frames for this 64-tick batch (full dump at frame 0 of window, change-only thereafter)
          std::string val_buf;
          for ( uint32_t t = 0; t < f_count; ++t )
          {
            const uint32_t global_f = f_start + t;
            const bool force_full = ( global_f == 0 );
            wout << "#" << fvpi.timestamps[global_f] << "\n";

            for ( size_t oi = 0; oi < output_specs.size(); ++oi )
            {
              const auto& os = output_specs[oi];
              const auto& sd = contexts[os.ctx_id].signals[os.sig_idx];
              const auto& st = states[os.ctx_id];
              const int w = os.width;
              val_buf.assign( static_cast<size_t>( w ), '0' );

              for ( const auto& br : sd.bits )
              {
                const int rel_bit = br.bit - sd.lsb;
                if ( rel_bit < 0 || rel_bit >= w )
                {
                  continue;
                }
                const uint64_t word = st.get_node_word( br.aig_node, br.inv );
                if ( ( word >> t ) & 1ULL )
                {
                  val_buf[static_cast<size_t>( w - 1 - rel_bit )] = '1';
                }
              }

              if ( force_full || prev_vals[oi] != val_buf )
              {
                if ( w == 1 )
                {
                  wout << val_buf[0] << os.vcd_id << "\n";
                }
                else
                {
                  wout << "b" << val_buf << " " << os.vcd_id << "\n";
                }
                prev_vals[oi] = val_buf;
              }
            }
          }
        }

        wout.close();
        total_frames_done.fetch_add( num_frames );
      }
      catch ( const std::exception& e )
      {
        std::cerr << "Error in window " << w_idx << ": " << e.what() << "\n";
        had_error.store( true );
        return;
      }
    }
  };

  std::vector<std::thread> threads;
  threads.reserve( num_threads );
  for ( unsigned int t = 0; t < num_threads; ++t )
  {
    threads.emplace_back( worker );
  }
  for ( auto& th : threads )
  {
    th.join();
  }

  if ( had_error.load() )
  {
    return 1;
  }

  // 8. Final single serial pass: concatenate VCD Header + window fragments -> merged.vcd
  {
    std::ofstream final_out( output_vcd, std::ios::binary );
    if ( !final_out.is_open() )
    {
      std::cerr << "Error: cannot open final merged VCD: " << output_vcd << "\n";
      return 1;
    }

    auto append_and_remove = [&]( const std::string& part_path ) -> bool {
      std::ifstream pin( part_path, std::ios::binary );
      if ( !pin.is_open() )
      {
        std::cerr << "Error: missing VCD fragment: " << part_path << "\n";
        return false;
      }
      final_out << pin.rdbuf();
      pin.close();
      std::remove( part_path.c_str() );
      return true;
    };

    if ( !append_and_remove( header_tmp ) )
    {
      return 1;
    }
    for ( uint32_t w = 0; w < num_windows; ++w )
    {
      if ( !append_and_remove( output_vcd + ".win_" + std::to_string( w ) + ".tmp" ) )
      {
        return 1;
      }
    }
    final_out.close();
  }

  const auto t_end = std::chrono::steady_clock::now();
  const double ms = std::chrono::duration<double, std::milli>( t_end - t_start ).count();

  std::cout << "Stage 2 Multi-FPGA Hierarchical Completion completed:\n"
            << "  Modules:  " << active_count << "/" << num_ctxs
            << " active, SCCs: " << schedule.size() << " (cyclic: " << cyclic_sccs
            << ", total_scc_iters: " << total_scc_iters.load() << ")\n"
            << "  Signals:  " << output_specs.size() << " hierarchical RTL signals\n"
            << "  Windows:  " << num_windows << " (" << total_frames_done.load()
            << " total ticks, " << num_threads << " threads)\n"
            << "  Output:   " << output_vcd << "\n"
            << "  Time:     " << ms << " ms\n";

  return 0;
}
