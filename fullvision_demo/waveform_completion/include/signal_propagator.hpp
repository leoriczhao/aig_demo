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
  \file signal_propagator.hpp
  \brief Loads RTL-to-AIG signal mappings and propagates sampled trace cycles
*/

#pragma once

#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "aig_simulator.hpp"
#include "trace_reader.hpp"

namespace fullvision
{

struct BitMapping
{
  int bit = 0;
  int aig_node = -1;
  bool inverted = false;
  std::string node_type;
};

struct SignalMapping
{
  std::string name;
  int width = 0;
  std::string type;
  bool is_sampled = false;
  bool internal_state = false;
  std::vector<BitMapping> bits;
};

class SignalPropagator
{
public:
  bool load_mapping( const std::string& mapping_filename );
  void bind_trace_signals( const TraceReader& trace );
  void set_output_filter( const std::unordered_set<std::string>& selected_signals );

  std::unordered_map<std::string, std::string> propagate_cycle(
      const TraceCycle& cycle,
      AIGSimulator& simulator ) const;

  const std::vector<SignalMapping>& signals() const
  {
    return signals_;
  }

  std::vector<const SignalMapping*> output_signals() const;

private:
  std::vector<SignalMapping> signals_;
  std::unordered_map<std::string, std::string> rtl_to_trace_name_;
  std::unordered_set<std::string> output_filter_;
};

} /* namespace fullvision */
