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
  \file aig_simulator.hpp
  \brief Mockturtle-backed AIG combinational simulator
*/

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include <mockturtle/networks/aig.hpp>

namespace fullvision
{

struct AIGStats
{
  uint32_t num_inputs = 0;
  uint32_t num_latches = 0;
  uint32_t num_outputs = 0;
  uint32_t num_ands = 0;
  uint32_t max_var = 0;
};

class AIGSimulator
{
public:
  bool load( const std::string& aig_filename );

  void reset_inputs();
  void set_variable_value( int aig_node, bool value );
  void evaluate();

  bool get_node_value( int aig_node, bool inverted = false ) const;

  const AIGStats& stats() const
  {
    return stats_;
  }

  const mockturtle::aig_network& network() const
  {
    return ntk_;
  }

private:
  mockturtle::aig_network ntk_;
  AIGStats stats_;

  // Maps AIGER variable index (0..max_var) to its exact mockturtle signal
  std::vector<mockturtle::aig_network::signal> var_to_signal_;
  std::vector<uint8_t> var_present_;

  // Input/latch values indexed by AIGER variable index (1..num_inputs+num_latches)
  std::vector<uint8_t> input_values_;

  // Evaluated node values indexed by ntk_.node_to_index(node)
  std::vector<uint8_t> node_values_;
};

} /* namespace fullvision */
