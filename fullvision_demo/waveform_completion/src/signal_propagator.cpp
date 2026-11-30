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
  \file signal_propagator.cpp
  \brief Signal mapping loader and per-cycle AIG propagation implementation
*/

#include "signal_propagator.hpp"

#include <algorithm>
#include <fstream>
#include <iostream>

#include <nlohmann/json.hpp>

namespace fullvision
{

bool SignalPropagator::load_mapping( const std::string& mapping_filename )
{
  signals_.clear();
  rtl_to_trace_name_.clear();

  std::ifstream in( mapping_filename );
  if ( !in.is_open() )
  {
    std::cerr << "Error: cannot open mapping JSON: " << mapping_filename << "\n";
    return false;
  }

  nlohmann::json root;
  try
  {
    in >> root;
  }
  catch ( const std::exception& e )
  {
    std::cerr << "Error: failed to parse mapping JSON: " << e.what() << "\n";
    return false;
  }

  if ( !root.contains( "signals" ) || !root["signals"].is_object() )
  {
    std::cerr << "Error: mapping JSON missing 'signals' object\n";
    return false;
  }

  for ( const auto& item : root["signals"].items() )
  {
    SignalMapping sig;
    sig.name = item.key();
    const auto& obj = item.value();
    sig.width = obj.value( "width", 1 );
    sig.type = obj.value( "type", "unknown" );
    sig.is_sampled = obj.value( "is_sampled", false );
    sig.internal_state = obj.value( "internal_state", false );

    if ( obj.contains( "bits" ) && obj["bits"].is_array() )
    {
      for ( const auto& b : obj["bits"] )
      {
        BitMapping bm;
        bm.bit = b.value( "bit", 0 );
        bm.aig_node = b.value( "aig_node", -1 );
        bm.inverted = b.value( "inverted", false );
        bm.node_type = b.value( "node_type", "optimized" );
        sig.bits.push_back( std::move( bm ) );
      }
    }

    if ( sig.width <= 0 && !sig.bits.empty() )
    {
      int max_bit = 0;
      for ( const auto& bm : sig.bits )
      {
        max_bit = std::max( max_bit, bm.bit );
      }
      sig.width = max_bit + 1;
    }

    signals_.push_back( std::move( sig ) );
  }

  // Deterministic ordering by signal name
  std::sort( signals_.begin(), signals_.end(),
             []( const SignalMapping& a, const SignalMapping& b ) {
               return a.name < b.name;
             } );

  return true;
}

void SignalPropagator::bind_trace_signals( const TraceReader& trace )
{
  rtl_to_trace_name_.clear();
  for ( const auto& sig : signals_ )
  {
    if ( !sig.is_sampled )
    {
      continue;
    }
    const auto resolved = trace.resolve_signal_name( sig.name );
    if ( resolved.has_value() )
    {
      rtl_to_trace_name_[sig.name] = *resolved;
    }
  }
}

void SignalPropagator::set_output_filter( const std::unordered_set<std::string>& selected_signals )
{
  output_filter_ = selected_signals;
}

std::vector<const SignalMapping*> SignalPropagator::output_signals() const
{
  std::vector<const SignalMapping*> out;
  for ( const auto& sig : signals_ )
  {
    if ( !output_filter_.empty() )
    {
      if ( output_filter_.count( sig.name ) > 0 )
      {
        out.push_back( &sig );
      }
    }
    else if ( !sig.internal_state )
    {
      out.push_back( &sig );
    }
  }
  return out;
}

std::unordered_map<std::string, std::string> SignalPropagator::propagate_cycle(
    const TraceCycle& cycle,
    AIGSimulator& simulator ) const
{
  simulator.reset_inputs();

  // 1. Feed all sampled inputs and latches into the AIG
  for ( const auto& sig : signals_ )
  {
    if ( !sig.is_sampled )
    {
      continue;
    }

    auto bind_it = rtl_to_trace_name_.find( sig.name );
    if ( bind_it == rtl_to_trace_name_.end() )
    {
      continue;
    }

    auto val_it = cycle.values.find( bind_it->second );
    if ( val_it == cycle.values.end() )
    {
      continue;
    }

    const std::string& bin_str = val_it->second;
    for ( const auto& bm : sig.bits )
    {
      if ( bm.aig_node > 0 && ( bm.node_type == "input" || bm.node_type == "latch" ) )
      {
        bool val = TraceReader::get_bit_value( bin_str, bm.bit );
        if ( bm.inverted )
        {
          val = !val;
        }
        simulator.set_variable_value( bm.aig_node, val );
      }
    }
  }

  // 2. Evaluate all combinational AND nodes
  simulator.evaluate();

  // 3. Reconstruct target RTL signals (all non-internal signals, or user-selected subset)
  const auto targets = output_signals();
  std::unordered_map<std::string, std::string> result;
  result.reserve( targets.size() );

  for ( const SignalMapping* sig_ptr : targets )
  {
    const SignalMapping& sig = *sig_ptr;
    const int width = std::max( 1, sig.width );
    std::string bits_str( static_cast<size_t>( width ), '0' );

    const std::string* sampled_bin = nullptr;
    if ( sig.is_sampled )
    {
      auto bind_it = rtl_to_trace_name_.find( sig.name );
      if ( bind_it != rtl_to_trace_name_.end() )
      {
        auto val_it = cycle.values.find( bind_it->second );
        if ( val_it != cycle.values.end() )
        {
          sampled_bin = &val_it->second;
        }
      }
    }

    for ( const auto& bm : sig.bits )
    {
      if ( bm.bit < 0 || bm.bit >= width )
      {
        continue;
      }

      bool bit_val = false;
      if ( bm.aig_node >= 0 && bm.node_type != "optimized" )
      {
        bit_val = simulator.get_node_value( bm.aig_node, bm.inverted );
      }
      else if ( sampled_bin != nullptr )
      {
        bit_val = TraceReader::get_bit_value( *sampled_bin, bm.bit );
      }

      bits_str[static_cast<size_t>( width - 1 - bm.bit )] = bit_val ? '1' : '0';
    }

    result[sig.name] = std::move( bits_str );
  }

  return result;
}

} /* namespace fullvision */
