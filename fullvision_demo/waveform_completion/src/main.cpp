/* fullvision_demo: FullVision waveform completion module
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
  \file main.cpp
  \brief CLI entry point for FullVision waveform completion
*/

#include <iostream>
#include <sstream>
#include <string>
#include <unordered_set>

#include "aig_simulator.hpp"
#include "signal_propagator.hpp"
#include "trace_reader.hpp"
#include "vcd_writer.hpp"

namespace
{

void print_usage( const char* prog )
{
  std::cout << "Usage: " << prog
            << " --aig <file.aag> --mapping <mapping.json> --trace <file.trace> --output <out.vcd>"
            << " [--signals <sig1,sig2,...>] [--scope <name>] [--timescale <unit>]\n";
}

std::unordered_set<std::string> parse_signal_list( const std::string& csv )
{
  std::unordered_set<std::string> out;
  std::istringstream iss( csv );
  std::string item;
  while ( std::getline( iss, item, ',' ) )
  {
    const size_t s = item.find_first_not_of( " \t" );
    if ( s == std::string::npos )
    {
      continue;
    }
    const size_t e = item.find_last_not_of( " \t" );
    out.insert( item.substr( s, e - s + 1 ) );
  }
  return out;
}

} /* namespace */

int main( int argc, char* argv[] )
{
  std::string aig_file;
  std::string mapping_file;
  std::string trace_file;
  std::string output_file;
  std::string signals_csv;
  std::string scope_name = "dut";
  std::string timescale = "1ps";

  for ( int i = 1; i < argc; ++i )
  {
    const std::string arg = argv[i];
    if ( arg == "-h" || arg == "--help" )
    {
      print_usage( argv[0] );
      return 0;
    }
    else if ( arg == "--aig" && i + 1 < argc )
    {
      aig_file = argv[++i];
    }
    else if ( arg == "--mapping" && i + 1 < argc )
    {
      mapping_file = argv[++i];
    }
    else if ( arg == "--trace" && i + 1 < argc )
    {
      trace_file = argv[++i];
    }
    else if ( arg == "--output" && i + 1 < argc )
    {
      output_file = argv[++i];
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
    else
    {
      std::cerr << "Error: unknown or incomplete option: " << arg << "\n";
      print_usage( argv[0] );
      return 1;
    }
  }

  if ( aig_file.empty() || mapping_file.empty() || trace_file.empty() || output_file.empty() )
  {
    std::cerr << "Error: --aig, --mapping, --trace, and --output are required\n";
    print_usage( argv[0] );
    return 1;
  }

  fullvision::AIGSimulator simulator;
  if ( !simulator.load( aig_file ) )
  {
    return 1;
  }

  const auto& stats = simulator.stats();
  std::cout << "Loaded AIG: inputs=" << stats.num_inputs
            << ", latches=" << stats.num_latches
            << ", outputs=" << stats.num_outputs
            << ", ands=" << stats.num_ands << "\n";

  fullvision::SignalPropagator propagator;
  if ( !propagator.load_mapping( mapping_file ) )
  {
    return 1;
  }
  if ( !signals_csv.empty() )
  {
    propagator.set_output_filter( parse_signal_list( signals_csv ) );
  }
  const auto out_sigs = propagator.output_signals();
  std::cout << "Loaded mapping: " << propagator.signals().size() << " total signals, "
            << out_sigs.size() << " output RTL signals\n";

  fullvision::TraceReader trace;
  if ( !trace.load( trace_file ) )
  {
    return 1;
  }
  std::cout << "Loaded trace: " << trace.signals().size() << " sampled signals, "
            << trace.cycles().size() << " cycles\n";

  propagator.bind_trace_signals( trace );

  fullvision::VCDWriter vcd;
  if ( !vcd.open( output_file ) )
  {
    return 1;
  }

  for ( const auto* sig : out_sigs )
  {
    vcd.add_signal( sig->name, sig->width );
  }
  vcd.write_header( scope_name, timescale );

  for ( const auto& cycle : trace.cycles() )
  {
    auto completed_values = propagator.propagate_cycle( cycle, simulator );
    vcd.write_cycle( cycle.timestamp, completed_values );
  }

  vcd.close();
  std::cout << "Wrote completed VCD to " << output_file << "\n";
  return 0;
}
