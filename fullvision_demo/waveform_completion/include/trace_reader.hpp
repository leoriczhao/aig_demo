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
  \file trace_reader.hpp
  \brief Reader for VPI-generated simulation trace files
*/

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace fullvision
{

struct TraceSignalInfo
{
  std::string name;
  int width = 1;
};

struct TraceCycle
{
  uint64_t timestamp = 0;
  std::unordered_map<std::string, std::string> values;
};

class TraceReader
{
public:
  bool load( const std::string& filename );

  const std::vector<TraceSignalInfo>& signals() const
  {
    return signals_;
  }

  const std::vector<TraceCycle>& cycles() const
  {
    return cycles_;
  }

  /*!
    \brief Extract bit value (LSB = index 0) from an MSB-first binary string.
    Non-'1' characters ('0', 'x', 'z', etc.) evaluate to false.
  */
  static bool get_bit_value( const std::string& bin_str, int bit_idx );

  /*!
    \brief Resolve a trace signal name that matches an RTL signal name.
    Matches exact name or a hierarchical suffix (".<rtl_name>").
  */
  std::optional<std::string> resolve_signal_name( const std::string& rtl_name ) const;

private:
  std::vector<TraceSignalInfo> signals_;
  std::vector<TraceCycle> cycles_;
};

} /* namespace fullvision */
