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
  \file aig_simulator.cpp
  \brief Mockturtle-backed AIG simulator implementation
*/

#include "aig_simulator.hpp"

#include <algorithm>
#include <fstream>
#include <iostream>

#ifndef FMT_HEADER_ONLY
#define FMT_HEADER_ONLY
#endif
#include <lorina/aiger.hpp>

namespace fullvision
{

namespace
{

class TrackingAigerReader : public lorina::aiger_reader
{
public:
  TrackingAigerReader(
      mockturtle::aig_network& ntk,
      AIGStats& stats,
      std::vector<mockturtle::aig_network::signal>& var_to_signal,
      std::vector<uint8_t>& var_present )
      : ntk_( ntk ),
        stats_( stats ),
        var_to_signal_( var_to_signal ),
        var_present_( var_present )
  {
  }

  void on_header( uint64_t m, uint64_t i, uint64_t l, uint64_t o, uint64_t a ) const override
  {
    stats_.max_var = static_cast<uint32_t>( m );
    stats_.num_inputs = static_cast<uint32_t>( i );
    stats_.num_latches = static_cast<uint32_t>( l );
    stats_.num_outputs = static_cast<uint32_t>( o );
    stats_.num_ands = static_cast<uint32_t>( a );

    var_to_signal_.assign( m + 1, ntk_.get_constant( false ) );
    var_present_.assign( m + 1, 0 );

    // Variable 0 is constant false
    var_to_signal_[0] = ntk_.get_constant( false );
    var_present_[0] = 1;

    // Variables 1..I are primary inputs
    for ( uint64_t idx = 1; idx <= i; ++idx )
    {
      var_to_signal_[idx] = ntk_.create_pi();
      var_present_[idx] = 1;
    }

    // Variables I+1..I+L are latches (materialized as PIs for single-cycle completion)
    for ( uint64_t idx = 1; idx <= l; ++idx )
    {
      var_to_signal_[i + idx] = ntk_.create_pi();
      var_present_[i + idx] = 1;
    }
  }

  void on_and( unsigned index, unsigned left_lit, unsigned right_lit ) const override
  {
    const uint32_t left_var = left_lit >> 1;
    const uint32_t right_var = right_lit >> 1;
    if ( index >= var_to_signal_.size() || left_var >= var_to_signal_.size() || right_var >= var_to_signal_.size() )
    {
      return;
    }

    auto left = var_to_signal_[left_var];
    if ( left_lit & 1u )
    {
      left = ntk_.create_not( left );
    }

    auto right = var_to_signal_[right_var];
    if ( right_lit & 1u )
    {
      right = ntk_.create_not( right );
    }

    var_to_signal_[index] = ntk_.create_and( left, right );
    var_present_[index] = 1;
  }

  void on_output( unsigned /*index*/, unsigned lit ) const override
  {
    outputs_.push_back( lit );
  }

  void on_latch( unsigned /*index*/, unsigned next, latch_init_value /*reset*/ ) const override
  {
    latch_nexts_.push_back( next );
  }

  void finalize() const
  {
    for ( unsigned lit : outputs_ )
    {
      const uint32_t var = lit >> 1;
      if ( var < var_to_signal_.size() )
      {
        auto sig = var_to_signal_[var];
        if ( lit & 1u )
        {
          sig = ntk_.create_not( sig );
        }
        ntk_.create_po( sig );
      }
    }
  }

private:
  mockturtle::aig_network& ntk_;
  AIGStats& stats_;
  std::vector<mockturtle::aig_network::signal>& var_to_signal_;
  std::vector<uint8_t>& var_present_;
  mutable std::vector<unsigned> outputs_;
  mutable std::vector<unsigned> latch_nexts_;
};

} /* namespace */

bool AIGSimulator::load( const std::string& aig_filename )
{
  ntk_ = mockturtle::aig_network{};
  stats_ = AIGStats{};
  var_to_signal_.clear();
  var_present_.clear();

  std::ifstream probe( aig_filename );
  if ( !probe.is_open() )
  {
    std::cerr << "Error: cannot open AIGER file: " << aig_filename << "\n";
    return false;
  }

  std::string magic;
  probe >> magic;
  probe.close();

  TrackingAigerReader reader( ntk_, stats_, var_to_signal_, var_present_ );
  lorina::return_code rc = lorina::return_code::parse_error;
  if ( magic == "aag" )
  {
    rc = lorina::read_ascii_aiger( aig_filename, reader );
  }
  else if ( magic == "aig" )
  {
    rc = lorina::read_aiger( aig_filename, reader );
  }
  else
  {
    std::cerr << "Error: unsupported AIGER header '" << magic << "' in " << aig_filename << "\n";
    return false;
  }

  if ( rc != lorina::return_code::success )
  {
    std::cerr << "Error: failed to parse AIGER file: " << aig_filename << "\n";
    return false;
  }

  reader.finalize();

  input_values_.assign( stats_.max_var + 1, 0 );
  node_values_.assign( ntk_.size(), 0 );
  return true;
}

void AIGSimulator::reset_inputs()
{
  std::fill( input_values_.begin(), input_values_.end(), 0 );
}

void AIGSimulator::set_variable_value( int aig_node, bool value )
{
  if ( aig_node <= 0 )
  {
    return;
  }
  const uint32_t idx = static_cast<uint32_t>( aig_node );
  if ( idx <= stats_.num_inputs + stats_.num_latches && idx < input_values_.size() )
  {
    input_values_[idx] = value ? 1 : 0;
  }
}

void AIGSimulator::evaluate()
{
  if ( node_values_.size() < ntk_.size() )
  {
    node_values_.assign( ntk_.size(), 0 );
  }

  // Constant false node
  const auto const0_node = ntk_.get_node( ntk_.get_constant( false ) );
  node_values_[ntk_.node_to_index( const0_node )] = 0;

  // Assign PI and latch values into network nodes
  const uint32_t total_cis = stats_.num_inputs + stats_.num_latches;
  for ( uint32_t var = 1; var <= total_cis && var < var_to_signal_.size(); ++var )
  {
    if ( !var_present_[var] )
    {
      continue;
    }
    const auto sig = var_to_signal_[var];
    const auto node = ntk_.get_node( sig );
    const bool val = ( input_values_[var] != 0 ) ^ ntk_.is_complemented( sig );
    node_values_[ntk_.node_to_index( node )] = val ? 1 : 0;
  }

  // Evaluate AND gates in topological order
  ntk_.foreach_gate( [&]( const auto& node ) {
    bool result = true;
    ntk_.foreach_fanin( node, [&]( const auto& fanin ) {
      const auto fanin_node = ntk_.get_node( fanin );
      const bool fanin_val = ( node_values_[ntk_.node_to_index( fanin_node )] != 0 ) ^
                             ntk_.is_complemented( fanin );
      result = result && fanin_val;
    } );
    node_values_[ntk_.node_to_index( node )] = result ? 1 : 0;
  } );
}

bool AIGSimulator::get_node_value( int aig_node, bool inverted ) const
{
  if ( aig_node < 0 )
  {
    return false;
  }
  const uint32_t idx = static_cast<uint32_t>( aig_node );
  if ( idx >= var_to_signal_.size() || !var_present_[idx] )
  {
    return false;
  }

  const auto sig = var_to_signal_[idx];
  const auto node = ntk_.get_node( sig );
  const bool base_val = ( node_values_[ntk_.node_to_index( node )] != 0 ) ^
                        ntk_.is_complemented( sig );
  return base_val ^ inverted;
}

} /* namespace fullvision */
