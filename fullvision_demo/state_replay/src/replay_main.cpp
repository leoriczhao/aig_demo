/* fullvision_demo: Stage 1 Verilator multi-threaded gtech state replayer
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
  \file replay_main.cpp
  \brief Generic multi-threaded Stage 1 state replayer using Verilator gtech model.

  Reads a sparse trace (full PI+Latch checkpoints every K ticks, PI-only between
  checkpoints), slices it into independent windows at each @checkpoint, replays
  windows in parallel using independent VerilatedContext + Vdut instances, and
  emits a complete per-tick state trace (all PI+Latch values at every tick) for
  Stage 2 AIG waveform completion.
*/

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "Vdut.h"
#include <verilated.h>
#include <verilated_syms.h>

#include "../../waveform_completion/include/fvstate.hpp"

namespace
{

struct SignalDecl
{
  std::string full_name;
  std::string short_name;
  int width = 1;
  bool is_latch = false;
};

struct TraceFrame
{
  uint64_t timestamp = 0;
  bool is_checkpoint = false;
  std::unordered_map<std::string, std::string> values;
};

struct ReplayWindow
{
  size_t start_idx = 0;
  size_t end_idx = 0; // exclusive
};

std::string trim( const std::string& s )
{
  const size_t start = s.find_first_not_of( " \t\r\n" );
  if ( start == std::string::npos )
  {
    return "";
  }
  const size_t end = s.find_last_not_of( " \t\r\n" );
  return s.substr( start, end - start + 1 );
}

std::string detect_dut_prefix( const std::vector<SignalDecl>& signals )
{
  // Find the signal with the fewest '.' separators (a top-level DUT port like "testbench.dut.clk").
  // Its prefix up to and including the last '.' is the DUT instance prefix ("testbench.dut.").
  size_t min_dots = std::string::npos;
  std::string best_prefix;
  for ( const auto& s : signals )
  {
    const size_t dots = static_cast<size_t>( std::count( s.full_name.begin(), s.full_name.end(), '.' ) );
    if ( dots == 0 )
    {
      return "";
    }
    if ( min_dots == std::string::npos || dots < min_dots )
    {
      min_dots = dots;
      const size_t last_dot = s.full_name.rfind( '.' );
      best_prefix = ( last_dot != std::string::npos ) ? s.full_name.substr( 0, last_dot + 1 ) : "";
    }
  }
  if ( !best_prefix.empty() )
  {
    // Verify all signals actually share best_prefix
    for ( const auto& s : signals )
    {
      if ( s.full_name.rfind( best_prefix, 0 ) != 0 )
      {
        return "";
      }
    }
  }
  return best_prefix;
}

std::string strip_dut_prefix( const std::string& full_name, const std::string& dut_prefix )
{
  if ( !dut_prefix.empty() && full_name.rfind( dut_prefix, 0 ) == 0 )
  {
    return full_name.substr( dut_prefix.size() );
  }
  const size_t dot = full_name.rfind( '.' );
  if ( dot != std::string::npos )
  {
    return full_name.substr( dot + 1 );
  }
  return full_name;
}

bool bit_from_bin_str( const std::string& bin_str, int bit_idx )
{
  if ( bit_idx < 0 || bin_str.empty() )
  {
    return false;
  }
  const size_t len = bin_str.size();
  if ( static_cast<size_t>( bit_idx ) >= len )
  {
    return false;
  }
  return bin_str[len - 1 - static_cast<size_t>( bit_idx )] == '1';
}

void write_verilated_var( const VerilatedVar* var, const std::string& bin_str )
{
  if ( var == nullptr || var->datap() == nullptr )
  {
    return;
  }

  const int bits = static_cast<int>( var->entBits() );
  switch ( var->vltype() )
  {
  case VLVT_UINT8:
  {
    uint8_t v = 0;
    for ( int b = 0; b < std::min( bits, 8 ); ++b )
    {
      if ( bit_from_bin_str( bin_str, b ) )
      {
        v |= static_cast<uint8_t>( 1u << b );
      }
    }
    *reinterpret_cast<uint8_t*>( var->datap() ) = v;
    break;
  }
  case VLVT_UINT16:
  {
    uint16_t v = 0;
    for ( int b = 0; b < std::min( bits, 16 ); ++b )
    {
      if ( bit_from_bin_str( bin_str, b ) )
      {
        v |= static_cast<uint16_t>( 1u << b );
      }
    }
    *reinterpret_cast<uint16_t*>( var->datap() ) = v;
    break;
  }
  case VLVT_UINT32:
  {
    uint32_t v = 0;
    for ( int b = 0; b < std::min( bits, 32 ); ++b )
    {
      if ( bit_from_bin_str( bin_str, b ) )
      {
        v |= ( 1u << b );
      }
    }
    *reinterpret_cast<uint32_t*>( var->datap() ) = v;
    break;
  }
  case VLVT_UINT64:
  {
    uint64_t v = 0;
    for ( int b = 0; b < std::min( bits, 64 ); ++b )
    {
      if ( bit_from_bin_str( bin_str, b ) )
      {
        v |= ( 1ULL << b );
      }
    }
    *reinterpret_cast<uint64_t*>( var->datap() ) = v;
    break;
  }
  case VLVT_WDATA:
  {
    const int words = ( bits + 31 ) / 32;
    auto* data = reinterpret_cast<WData*>( var->datap() );
    for ( int w = 0; w < words; ++w )
    {
      uint32_t word_val = 0;
      for ( int b = 0; b < 32; ++b )
      {
        const int bit_idx = w * 32 + b;
        if ( bit_idx < bits && bit_from_bin_str( bin_str, bit_idx ) )
        {
          word_val |= ( 1u << b );
        }
      }
      data[w] = word_val;
    }
    break;
  }
  default:
    break;
  }
}

std::string read_verilated_var( const VerilatedVar* var, int width )
{
  const int w = std::max( 1, width );
  std::string out( static_cast<size_t>( w ), '0' );
  if ( var == nullptr || var->datap() == nullptr )
  {
    return out;
  }

  const int bits = std::min( w, static_cast<int>( var->entBits() ) );
  switch ( var->vltype() )
  {
  case VLVT_UINT8:
  {
    const uint8_t v = *reinterpret_cast<const uint8_t*>( var->datap() );
    for ( int b = 0; b < std::min( bits, 8 ); ++b )
    {
      out[static_cast<size_t>( w - 1 - b )] = ( ( v >> b ) & 1u ) ? '1' : '0';
    }
    break;
  }
  case VLVT_UINT16:
  {
    const uint16_t v = *reinterpret_cast<const uint16_t*>( var->datap() );
    for ( int b = 0; b < std::min( bits, 16 ); ++b )
    {
      out[static_cast<size_t>( w - 1 - b )] = ( ( v >> b ) & 1u ) ? '1' : '0';
    }
    break;
  }
  case VLVT_UINT32:
  {
    const uint32_t v = *reinterpret_cast<const uint32_t*>( var->datap() );
    for ( int b = 0; b < std::min( bits, 32 ); ++b )
    {
      out[static_cast<size_t>( w - 1 - b )] = ( ( v >> b ) & 1u ) ? '1' : '0';
    }
    break;
  }
  case VLVT_UINT64:
  {
    const uint64_t v = *reinterpret_cast<const uint64_t*>( var->datap() );
    for ( int b = 0; b < std::min( bits, 64 ); ++b )
    {
      out[static_cast<size_t>( w - 1 - b )] = ( ( v >> b ) & 1ULL ) ? '1' : '0';
    }
    break;
  }
  case VLVT_WDATA:
  {
    const auto* data = reinterpret_cast<const WData*>( var->datap() );
    for ( int b = 0; b < bits; ++b )
    {
      const uint32_t word_val = data[b / 32];
      out[static_cast<size_t>( w - 1 - b )] = ( ( word_val >> ( b % 32 ) ) & 1u ) ? '1' : '0';
    }
    break;
  }
  default:
    break;
  }

  return out;
}

std::vector<VerilatedVar*> find_vars_in_context(
    VerilatedContext* ctx,
    const std::string& short_name,
    bool prefer_internal )
{
  std::vector<VerilatedVar*> matches;
  const VerilatedScopeNameMap* scopes = ctx->scopeNameMap();
  if ( scopes == nullptr )
  {
    return matches;
  }
  const std::string escaped_space = "\\" + short_name + " ";
  const std::string escaped_nospace = "\\" + short_name;
  for ( const auto& kv : *scopes )
  {
    const VerilatedScope* scope = kv.second;
    if ( scope == nullptr )
    {
      continue;
    }
    VerilatedVar* v = scope->varFind( short_name.c_str() );
    if ( v == nullptr )
    {
      v = scope->varFind( escaped_space.c_str() );
    }
    if ( v == nullptr )
    {
      v = scope->varFind( escaped_nospace.c_str() );
    }
    if ( v != nullptr )
    {
      matches.push_back( v );
    }
  }
  // For latches (e.g. `output reg div_cnt`), Verilator registers BOTH the TOP output port
  // (VLVD_OUT) and the internal backing reg (VLVD_NODIR). Put the preferred one first so
  // reads return the authoritative register and writes update all copies.
  if ( matches.size() > 1 )
  {
    std::stable_sort( matches.begin(), matches.end(), [&]( const VerilatedVar* a, const VerilatedVar* b ) {
      const bool a_pref = prefer_internal ? ( a->vldir() == VLVD_NODIR ) : ( a->vldir() == VLVD_IN );
      const bool b_pref = prefer_internal ? ( b->vldir() == VLVD_NODIR ) : ( b->vldir() == VLVD_IN );
      return a_pref && !b_pref;
    } );
  }
  return matches;
}

bool load_sparse_trace(
    const std::string& filename,
    std::vector<SignalDecl>& signals,
    std::vector<TraceFrame>& frames,
    int64_t& tick_period,
    int& checkpoint_interval )
{
  signals.clear();
  frames.clear();
  tick_period = 0;
  checkpoint_interval = 1;

  std::ifstream in( filename );
  if ( !in.is_open() )
  {
    std::cerr << "Error: cannot open sparse trace: " << filename << "\n";
    return false;
  }

  bool in_signals = false;
  bool has_frame = false;
  TraceFrame current;

  std::string raw;
  while ( std::getline( in, raw ) )
  {
    const std::string line = trim( raw );
    if ( line.empty() )
    {
      continue;
    }

    if ( line.rfind( "$tick_period", 0 ) == 0 )
    {
      std::istringstream iss( line );
      std::string tag;
      iss >> tag >> tick_period;
      continue;
    }
    if ( line.rfind( "$checkpoint_interval", 0 ) == 0 )
    {
      std::istringstream iss( line );
      std::string tag;
      iss >> tag >> checkpoint_interval;
      continue;
    }
    if ( line.rfind( "$signals", 0 ) == 0 )
    {
      in_signals = true;
      continue;
    }
    if ( line == "$end" )
    {
      in_signals = false;
      continue;
    }
    if ( line[0] == '$' )
    {
      continue;
    }

    if ( in_signals )
    {
      std::istringstream iss( line );
      SignalDecl decl;
      std::string kind = "input";
      if ( iss >> decl.full_name >> decl.width )
      {
        iss >> kind;
        decl.is_latch = ( kind == "latch" );
        signals.push_back( std::move( decl ) );
      }
      continue;
    }

    if ( line[0] == '#' )
    {
      if ( has_frame )
      {
        frames.push_back( std::move( current ) );
        current = TraceFrame{};
      }
      std::istringstream iss( line.substr( 1 ) );
      std::string marker;
      iss >> current.timestamp >> marker;
      current.is_checkpoint = ( marker == "@checkpoint" ) || marker.empty();
      has_frame = true;
      continue;
    }

    if ( has_frame )
    {
      std::istringstream iss( line );
      std::string name;
      std::string val;
      if ( iss >> name >> val )
      {
        current.values[name] = val;
      }
    }
  }

  if ( has_frame )
  {
    frames.push_back( std::move( current ) );
  }

  const std::string dut_prefix = detect_dut_prefix( signals );
  for ( auto& decl : signals )
  {
    decl.short_name = strip_dut_prefix( decl.full_name, dut_prefix );
  }

  return true;
}

void print_usage( const char* prog )
{
  std::cout << "Usage: " << prog
            << " --input <sparse.trace> [--output <full_state.trace>]"
            << " [--fvstate-dir <dir> --fpga-id <k>]"
            << " [--clk <clk_signal_name>] [--clock-cuts <cut1,cut2,...>] [--threads <N>]\n";
}

} /* namespace */

int main( int argc, char* argv[] )
{
  std::string input_file;
  std::string output_file;
  std::string fvstate_dir;
  uint32_t fpga_id = 0;
  std::string clk_short_name = "clk";
  std::string clock_cuts_csv;
  unsigned int requested_threads = 0;

  for ( int i = 1; i < argc; ++i )
  {
    const std::string arg = argv[i];
    if ( arg == "-h" || arg == "--help" )
    {
      print_usage( argv[0] );
      return 0;
    }
    else if ( arg == "--input" && i + 1 < argc )
    {
      input_file = argv[++i];
    }
    else if ( arg == "--output" && i + 1 < argc )
    {
      output_file = argv[++i];
    }
    else if ( arg == "--fvstate-dir" && i + 1 < argc )
    {
      fvstate_dir = argv[++i];
    }
    else if ( arg == "--fpga-id" && i + 1 < argc )
    {
      fpga_id = static_cast<uint32_t>( std::stoul( argv[++i] ) );
    }
    else if ( arg == "--clk" && i + 1 < argc )
    {
      clk_short_name = argv[++i];
    }
    else if ( arg == "--clock-cuts" && i + 1 < argc )
    {
      clock_cuts_csv = argv[++i];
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

  if ( input_file.empty() || ( output_file.empty() && fvstate_dir.empty() ) )
  {
    std::cerr << "Error: --input and at least one of --output / --fvstate-dir are required\n";
    print_usage( argv[0] );
    return 1;
  }

  const auto t_start = std::chrono::steady_clock::now();

  std::vector<SignalDecl> signals;
  std::vector<TraceFrame> frames;
  int64_t tick_period = 0;
  int checkpoint_interval = 1;

  if ( !load_sparse_trace( input_file, signals, frames, tick_period, checkpoint_interval ) )
  {
    return 1;
  }
  if ( frames.empty() )
  {
    std::cerr << "Error: sparse trace contains no frames\n";
    return 1;
  }

  // Partition frames into independent windows anchored at every @checkpoint
  std::vector<ReplayWindow> windows;
  for ( size_t i = 0; i < frames.size(); ++i )
  {
    if ( i == 0 || frames[i].is_checkpoint )
    {
      if ( !windows.empty() )
      {
        windows.back().end_idx = i;
      }
      windows.push_back( ReplayWindow{ i, frames.size() } );
    }
  }

  const bool emit_text_trace = !output_file.empty();
  const bool emit_fvstate = !fvstate_dir.empty();

  // Prepare text output storage only when text trace is requested
  std::vector<std::vector<std::string>> full_values;
  if ( emit_text_trace )
  {
    full_values.assign( frames.size(), std::vector<std::string>( signals.size() ) );
  }

  // Precompute local latch bit layout for compact .fvstate output
  std::vector<size_t> latch_sig_indices;
  std::vector<fullvision::FvStateSignalEntry> fvstate_latch_entries;
  uint32_t total_latch_bits = 0;
  for ( size_t s = 0; s < signals.size(); ++s )
  {
    if ( signals[s].is_latch )
    {
      latch_sig_indices.push_back( s );
      fullvision::FvStateSignalEntry e;
      e.name = signals[s].short_name;
      e.width = static_cast<uint32_t>( std::max( 1, signals[s].width ) );
      e.bit_offset = total_latch_bits;
      total_latch_bits += e.width;
      fvstate_latch_entries.push_back( std::move( e ) );
    }
  }

  // Identify clock signal indices (supports comma-separated multi-clock list AND --clock-cuts)
  std::vector<int> clk_sig_indices;
  std::vector<uint8_t> is_clk_signal( signals.size(), 0 );
  {
    auto add_clock_list = [&]( const std::string& csv ) {
      std::istringstream iss( csv );
      std::string item;
      while ( std::getline( iss, item, ',' ) )
      {
        const std::string cname = trim( item );
        if ( cname.empty() )
        {
          continue;
        }
        for ( size_t i = 0; i < signals.size(); ++i )
        {
          if ( !signals[i].is_latch && signals[i].short_name == cname && !is_clk_signal[i] )
          {
            clk_sig_indices.push_back( static_cast<int>( i ) );
            is_clk_signal[i] = 1;
            break;
          }
        }
      }
    };
    add_clock_list( clk_short_name );
    add_clock_list( clock_cuts_csv );
  }

  const unsigned int hw_threads = std::max( 1u, std::thread::hardware_concurrency() );
  const unsigned int num_threads = std::min<unsigned int>(
      static_cast<unsigned int>( windows.size() ),
      ( requested_threads > 0 ) ? requested_threads : hw_threads );

  std::atomic<size_t> next_window{ 0 };
  std::atomic<bool> had_error{ false };

  auto worker = [&]() {
    auto ctx = std::make_unique<VerilatedContext>();
    auto dut = std::make_unique<Vdut>( ctx.get(), "dut" );

    // Bind every trace signal to ALL matching VerilatedVar* across scopes (e.g. both
    // TOP output port and internal backing reg for `output reg`). Also bind per-bit
    // `\<name>_reg[b] ` regs if Yosys split a partially-driven register vector.
    std::vector<std::vector<VerilatedVar*>> vars( signals.size() );
    std::vector<std::vector<VerilatedVar*>> backing_bit_regs( signals.size() );
    for ( size_t i = 0; i < signals.size(); ++i )
    {
      vars[i] = find_vars_in_context( ctx.get(), signals[i].short_name, signals[i].is_latch );
      if ( vars[i].empty() )
      {
        std::cerr << "Warning: VerilatedVar not found for signal: "
                  << signals[i].short_name << "\n";
      }
      else if ( signals[i].is_latch )
      {
        bool any_cont = false;
        for ( VerilatedVar* v : vars[i] )
        {
          if ( v->isContinuously() )
          {
            any_cont = true;
            break;
          }
        }
        if ( any_cont )
        {
          backing_bit_regs[i].resize( static_cast<size_t>( signals[i].width ), nullptr );
          for ( int b = 0; b < signals[i].width; ++b )
          {
            const std::string reg_bit_name = signals[i].short_name + "_reg[" + std::to_string( b ) + "]";
            auto bit_vars = find_vars_in_context( ctx.get(), reg_bit_name, true );
            if ( !bit_vars.empty() )
            {
              backing_bit_regs[i][static_cast<size_t>( b )] = bit_vars.front();
            }
          }
        }
      }
    }

    auto write_signal = [&]( size_t s, const std::string& bin_str ) {
      for ( VerilatedVar* v : vars[s] )
      {
        write_verilated_var( v, bin_str );
      }
      if ( !backing_bit_regs[s].empty() )
      {
        for ( size_t b = 0; b < backing_bit_regs[s].size(); ++b )
        {
          if ( backing_bit_regs[s][b] != nullptr )
          {
            const std::string bit_val = bit_from_bin_str( bin_str, static_cast<int>( b ) ) ? "1" : "0";
            write_verilated_var( backing_bit_regs[s][b], bit_val );
          }
        }
      }
    };

    auto read_signal = [&]( size_t s ) -> std::string {
      VerilatedVar* primary = vars[s].empty() ? nullptr : vars[s].front();
      return read_verilated_var( primary, signals[s].width );
    };

    while ( true )
    {
      const size_t w_idx = next_window.fetch_add( 1 );
      if ( w_idx >= windows.size() )
      {
        break;
      }

      const ReplayWindow win = windows[w_idx];
      const uint32_t win_frames = static_cast<uint32_t>( win.end_idx - win.start_idx );
      fullvision::FvStateFile fvstate;
      if ( emit_fvstate )
      {
        fvstate.fpga_id = fpga_id;
        fvstate.window_id = static_cast<uint32_t>( w_idx );
        fvstate.num_frames = win_frames;
        fvstate.num_bits = total_latch_bits;
        fvstate.signals = fvstate_latch_entries;
        fvstate.timestamps.resize( win_frames );
        fvstate.words.assign( static_cast<size_t>( fvstate.num_blocks() ) * total_latch_bits, 0ULL );
      }

      auto record_fvstate_frame = [&]( uint32_t local_f, size_t global_f ) {
        if ( !emit_fvstate )
        {
          return;
        }
        fvstate.timestamps[local_f] = frames[global_f].timestamp;
        for ( size_t li = 0; li < latch_sig_indices.size(); ++li )
        {
          const size_t s = latch_sig_indices[li];
          const std::string val_str = read_signal( s );
          const uint32_t w = fvstate_latch_entries[li].width;
          const uint32_t base_off = fvstate_latch_entries[li].bit_offset;
          for ( uint32_t b = 0; b < w; ++b )
          {
            if ( bit_from_bin_str( val_str, static_cast<int>( b ) ) )
            {
              fvstate.set_bit( local_f, base_off + b, true );
            }
          }
        }
      };

      std::vector<bool> prev_clk_vals( clk_sig_indices.size(), false );

      // 1. Anchor window at checkpoint frame (win.start_idx) using 2-pass latch lock:
      //    Pass 1 syncs Verilator's internal __Vtrigprevexpr for ALL clocks (primary,
      //    negedge, gated, derived, and cross-FPGA clock cuts) to the checkpoint state.
      //    Pass 2 re-injects all checkpoint latches without any clock edge firing.
      {
        const TraceFrame& ckpt = frames[win.start_idx];

        // Pass 1: inject all checkpoint PIs and Latches, then eval to align all clock triggers
        for ( size_t s = 0; s < signals.size(); ++s )
        {
          auto it = ckpt.values.find( signals[s].full_name );
          if ( it != ckpt.values.end() )
          {
            write_signal( s, it->second );
          }
        }
        dut->eval();

        // Pass 2: re-inject all checkpoint Latches so any edge fired during Pass 1 is undone
        for ( size_t s = 0; s < signals.size(); ++s )
        {
          auto it = ckpt.values.find( signals[s].full_name );
          if ( it != ckpt.values.end() )
          {
            if ( signals[s].is_latch )
            {
              write_signal( s, it->second );
            }
            if ( emit_text_trace )
            {
              full_values[win.start_idx][s] = it->second;
            }
          }
          else if ( emit_text_trace )
          {
            full_values[win.start_idx][s] = read_signal( s );
          }
        }
        dut->eval();
        record_fvstate_frame( 0, win.start_idx );

        for ( size_t c = 0; c < clk_sig_indices.size(); ++c )
        {
          const int s = clk_sig_indices[c];
          auto it = ckpt.values.find( signals[s].full_name );
          if ( it != ckpt.values.end() )
          {
            prev_clk_vals[c] = bit_from_bin_str( it->second, 0 );
          }
        }
      }

      // 2. Replay remaining PI-only ticks in this window
      for ( size_t f = win.start_idx + 1; f < win.end_idx; ++f )
      {
        const TraceFrame& frame = frames[f];
        bool any_clk_changed = false;
        std::vector<bool> cur_clk_vals = prev_clk_vals;
        std::vector<std::string> cur_clk_strs( clk_sig_indices.size() );

        for ( size_t c = 0; c < clk_sig_indices.size(); ++c )
        {
          const int s = clk_sig_indices[c];
          auto it = frame.values.find( signals[s].full_name );
          if ( it != frame.values.end() )
          {
            cur_clk_strs[c] = it->second;
            cur_clk_vals[c] = bit_from_bin_str( cur_clk_strs[c], 0 );
            if ( cur_clk_vals[c] != prev_clk_vals[c] )
            {
              any_clk_changed = true;
            }
          }
          else
          {
            cur_clk_strs[c] = prev_clk_vals[c] ? "1" : "0";
          }
        }

        if ( any_clk_changed )
        {
          // Phase 1: toggle changed clock(s) first so posedge/negedge/gated/derived FFs
          // latch the stable pre-edge combinational cones from tick f-1.
          for ( size_t c = 0; c < clk_sig_indices.size(); ++c )
          {
            const int s = clk_sig_indices[c];
            write_signal( static_cast<size_t>( s ), cur_clk_strs[c] );
          }
          dut->eval();

          // Phase 2: apply all non-clock PIs from tick f and settle combinational cones.
          for ( size_t s = 0; s < signals.size(); ++s )
          {
            if ( signals[s].is_latch || is_clk_signal[s] )
            {
              continue;
            }
            auto it = frame.values.find( signals[s].full_name );
            if ( it != frame.values.end() )
            {
              write_signal( s, it->second );
            }
          }
          dut->eval();
        }
        else
        {
          // No primary clock edge: apply all PIs and evaluate combinational updates.
          for ( size_t s = 0; s < signals.size(); ++s )
          {
            if ( signals[s].is_latch )
            {
              continue;
            }
            auto it = frame.values.find( signals[s].full_name );
            if ( it != frame.values.end() )
            {
              write_signal( s, it->second );
            }
          }
          dut->eval();
        }

        prev_clk_vals = cur_clk_vals;

        // Capture full state (PIs from trace + reconstructed Latches from gtech)
        if ( emit_text_trace )
        {
          for ( size_t s = 0; s < signals.size(); ++s )
          {
            if ( !signals[s].is_latch )
            {
              auto it = frame.values.find( signals[s].full_name );
              if ( it != frame.values.end() )
              {
                full_values[f][s] = it->second;
                continue;
              }
            }
            full_values[f][s] = read_signal( s );
          }
        }
        record_fvstate_frame( static_cast<uint32_t>( f - win.start_idx ), f );
      }

      if ( emit_fvstate )
      {
        const std::string fpath = fvstate_dir + "/state_fpga_" + std::to_string( fpga_id )
            + "_win_" + std::to_string( w_idx ) + ".fvstate";
        if ( !fvstate.write( fpath ) )
        {
          std::cerr << "Error: cannot write fvstate file: " << fpath << "\n";
          had_error.store( true );
        }
      }
    }

    dut->final();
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

  size_t sparse_entries = 0;
  size_t full_entries = 0;
  for ( size_t f = 0; f < frames.size(); ++f )
  {
    sparse_entries += frames[f].values.size();
  }

  if ( emit_text_trace )
  {
    // Write merged full per-tick state trace (directly consumable by Stage 2 waveform_completion)
    std::ofstream out( output_file );
    if ( !out.is_open() )
    {
      std::cerr << "Error: cannot open output state trace: " << output_file << "\n";
      return 1;
    }

    out << "$signals " << signals.size() << "\n";
    for ( const auto& sig : signals )
    {
      out << sig.full_name << " " << sig.width << "\n";
    }
    out << "$end\n";

    for ( size_t f = 0; f < frames.size(); ++f )
    {
      out << "#" << frames[f].timestamp << "\n";
      for ( size_t s = 0; s < signals.size(); ++s )
      {
        out << signals[s].full_name << " " << full_values[f][s] << "\n";
        ++full_entries;
      }
    }
    out.close();
  }

  const auto t_end = std::chrono::steady_clock::now();
  const double ms = std::chrono::duration<double, std::milli>( t_end - t_start ).count();

  std::cout << "Stage 1 State Replay completed:\n"
            << "  Windows: " << windows.size() << " (checkpoint_interval=" << checkpoint_interval
            << ", tick_period=" << tick_period << ", fpga_id=" << fpga_id << ")\n"
            << "  Ticks:   " << frames.size() << ", Threads: " << num_threads
            << ", ClockSigs: " << clk_sig_indices.size() << "\n"
            << "  Entries: " << sparse_entries << " (sparse) -> "
            << ( emit_text_trace ? std::to_string( full_entries ) + " (full text)" : std::to_string( total_latch_bits ) + " dff bits/tick (fvstate)" )
            << "\n"
            << "  Time:    " << ms << " ms\n";

  return 0;
}
