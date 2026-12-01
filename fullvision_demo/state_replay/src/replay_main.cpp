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

std::string extract_short_name( const std::string& full_name )
{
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

VerilatedVar* find_var_in_context( VerilatedContext* ctx, const std::string& short_name )
{
  const VerilatedScopeNameMap* scopes = ctx->scopeNameMap();
  if ( scopes == nullptr )
  {
    return nullptr;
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
    if ( VerilatedVar* v = scope->varFind( short_name.c_str() ) )
    {
      return v;
    }
    if ( VerilatedVar* v = scope->varFind( escaped_space.c_str() ) )
    {
      return v;
    }
    if ( VerilatedVar* v = scope->varFind( escaped_nospace.c_str() ) )
    {
      return v;
    }
  }
  return nullptr;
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
        decl.short_name = extract_short_name( decl.full_name );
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

  return true;
}

void print_usage( const char* prog )
{
  std::cout << "Usage: " << prog
            << " --input <sparse.trace> --output <full_state.trace>"
            << " [--clk <clk_signal_name>] [--threads <N>]\n";
}

} /* namespace */

int main( int argc, char* argv[] )
{
  std::string input_file;
  std::string output_file;
  std::string clk_short_name = "clk";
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
    else if ( arg == "--clk" && i + 1 < argc )
    {
      clk_short_name = argv[++i];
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

  if ( input_file.empty() || output_file.empty() )
  {
    std::cerr << "Error: --input and --output are required\n";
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

  // Prepare output storage: one full value list (aligned with `signals`) per frame
  std::vector<std::vector<std::string>> full_values(
      frames.size(), std::vector<std::string>( signals.size() ) );

  // Identify clock signal index
  int clk_sig_idx = -1;
  for ( size_t i = 0; i < signals.size(); ++i )
  {
    if ( !signals[i].is_latch && signals[i].short_name == clk_short_name )
    {
      clk_sig_idx = static_cast<int>( i );
      break;
    }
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

    // Bind every trace signal to its VerilatedVar* once per thread.
    // If Yosys split a partially-driven register vector (e.g. __fv_ff_2) into
    // a continuous wire + per-bit `\<name>_reg[b] ` regs, also bind each backing bit reg.
    std::vector<VerilatedVar*> vars( signals.size(), nullptr );
    std::vector<std::vector<VerilatedVar*>> backing_bit_regs( signals.size() );
    for ( size_t i = 0; i < signals.size(); ++i )
    {
      vars[i] = find_var_in_context( ctx.get(), signals[i].short_name );
      if ( vars[i] == nullptr )
      {
        std::cerr << "Warning: VerilatedVar not found for signal: "
                  << signals[i].short_name << "\n";
      }
      else if ( signals[i].is_latch && vars[i]->isContinuously() )
      {
        backing_bit_regs[i].resize( static_cast<size_t>( signals[i].width ), nullptr );
        for ( int b = 0; b < signals[i].width; ++b )
        {
          const std::string reg_bit_name = signals[i].short_name + "_reg[" + std::to_string( b ) + "]";
          backing_bit_regs[i][static_cast<size_t>( b )] = find_var_in_context( ctx.get(), reg_bit_name );
        }
      }
    }

    auto write_signal = [&]( size_t s, const std::string& bin_str ) {
      write_verilated_var( vars[s], bin_str );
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

    while ( true )
    {
      const size_t w_idx = next_window.fetch_add( 1 );
      if ( w_idx >= windows.size() )
      {
        break;
      }

      const ReplayWindow win = windows[w_idx];
      bool prev_clk = false;

      // 1. Anchor window at checkpoint frame (win.start_idx)
      {
        const TraceFrame& ckpt = frames[win.start_idx];

        // Step A: sync Verilator's internal previous-clock trigger to checkpoint clk
        if ( clk_sig_idx >= 0 && vars[clk_sig_idx] != nullptr )
        {
          auto it = ckpt.values.find( signals[clk_sig_idx].full_name );
          if ( it != ckpt.values.end() )
          {
            prev_clk = bit_from_bin_str( it->second, 0 );
            write_verilated_var( vars[clk_sig_idx], it->second );
          }
        }
        dut->eval();

        // Step B: inject checkpoint PI and Latch state without triggering a spurious edge
        for ( size_t s = 0; s < signals.size(); ++s )
        {
          auto it = ckpt.values.find( signals[s].full_name );
          if ( it != ckpt.values.end() )
          {
            write_signal( s, it->second );
            full_values[win.start_idx][s] = it->second;
          }
          else
          {
            full_values[win.start_idx][s] = read_verilated_var( vars[s], signals[s].width );
          }
        }
        dut->eval();
      }

      // 2. Replay remaining PI-only ticks in this window
      for ( size_t f = win.start_idx + 1; f < win.end_idx; ++f )
      {
        const TraceFrame& frame = frames[f];
        bool cur_clk = prev_clk;
        std::string cur_clk_str = prev_clk ? "1" : "0";

        if ( clk_sig_idx >= 0 )
        {
          auto it = frame.values.find( signals[clk_sig_idx].full_name );
          if ( it != frame.values.end() )
          {
            cur_clk_str = it->second;
            cur_clk = bit_from_bin_str( cur_clk_str, 0 );
          }
        }

        if ( !prev_clk && cur_clk && clk_sig_idx >= 0 )
        {
          // Rising edge: advance clock first so FFs latch the stable pre-edge PIs
          // from tick f-1, then apply post-edge PIs from tick f.
          write_verilated_var( vars[clk_sig_idx], cur_clk_str );
          dut->eval();

          for ( size_t s = 0; s < signals.size(); ++s )
          {
            if ( signals[s].is_latch || static_cast<int>( s ) == clk_sig_idx )
            {
              continue;
            }
            auto it = frame.values.find( signals[s].full_name );
            if ( it != frame.values.end() )
            {
              write_verilated_var( vars[s], it->second );
            }
          }
          dut->eval();
        }
        else
        {
          // Level / falling edge: apply all PIs (including clk) and evaluate.
          for ( size_t s = 0; s < signals.size(); ++s )
          {
            if ( signals[s].is_latch )
            {
              continue;
            }
            auto it = frame.values.find( signals[s].full_name );
            if ( it != frame.values.end() )
            {
              write_verilated_var( vars[s], it->second );
            }
          }
          dut->eval();
        }

        prev_clk = cur_clk;

        // Capture full state (PIs from trace + reconstructed Latches from gtech)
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
          full_values[f][s] = read_verilated_var( vars[s], signals[s].width );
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

  size_t sparse_entries = 0;
  size_t full_entries = 0;
  for ( size_t f = 0; f < frames.size(); ++f )
  {
    sparse_entries += frames[f].values.size();
    out << "#" << frames[f].timestamp << "\n";
    for ( size_t s = 0; s < signals.size(); ++s )
    {
      out << signals[s].full_name << " " << full_values[f][s] << "\n";
      ++full_entries;
    }
  }
  out.close();

  const auto t_end = std::chrono::steady_clock::now();
  const double ms = std::chrono::duration<double, std::milli>( t_end - t_start ).count();

  std::cout << "Stage 1 State Replay completed:\n"
            << "  Windows: " << windows.size() << " (checkpoint_interval=" << checkpoint_interval
            << ", tick_period=" << tick_period << ")\n"
            << "  Ticks:   " << frames.size() << ", Threads: " << num_threads << "\n"
            << "  Entries: " << sparse_entries << " (sparse) -> " << full_entries << " (full state)\n"
            << "  Time:    " << ms << " ms\n";

  return 0;
}
