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
  \file trace_reader.cpp
  \brief Implementation of VPI trace file reader
*/

#include "trace_reader.hpp"

#include <fstream>
#include <iostream>
#include <sstream>

namespace fullvision
{

namespace
{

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

} /* namespace */

bool TraceReader::load( const std::string& filename )
{
  signals_.clear();
  cycles_.clear();

  std::ifstream in( filename );
  if ( !in.is_open() )
  {
    std::cerr << "Error: cannot open trace file: " << filename << "\n";
    return false;
  }

  bool in_header = false;
  bool has_cycle = false;
  TraceCycle current_cycle;

  std::string raw_line;
  while ( std::getline( in, raw_line ) )
  {
    const std::string line = trim( raw_line );
    if ( line.empty() )
    {
      continue;
    }

    if ( line.rfind( "$signals", 0 ) == 0 )
    {
      in_header = true;
      continue;
    }

    if ( line == "$end" )
    {
      in_header = false;
      continue;
    }

    // Skip metadata directives such as $tick_period / $checkpoint_interval
    if ( line[0] == '$' )
    {
      continue;
    }

    if ( in_header )
    {
      std::istringstream iss( line );
      TraceSignalInfo info;
      if ( iss >> info.name >> info.width )
      {
        signals_.push_back( std::move( info ) );
      }
      continue;
    }

    if ( line[0] == '#' )
    {
      if ( has_cycle )
      {
        cycles_.push_back( std::move( current_cycle ) );
        current_cycle = TraceCycle{};
      }
      try
      {
        current_cycle.timestamp = std::stoull( line.substr( 1 ) );
      }
      catch ( const std::exception& e )
      {
        std::cerr << "Error: invalid timestamp in trace: " << line << " (" << e.what() << ")\n";
        return false;
      }
      has_cycle = true;
      continue;
    }

    if ( has_cycle )
    {
      std::istringstream iss( line );
      std::string name;
      std::string value;
      if ( iss >> name >> value )
      {
        current_cycle.values[name] = value;
      }
    }
  }

  if ( has_cycle )
  {
    cycles_.push_back( std::move( current_cycle ) );
  }

  return true;
}

bool TraceReader::get_bit_value( const std::string& bin_str, int bit_idx )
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

  // Binary strings in trace are MSB-first (index 0 is rightmost character)
  const char c = bin_str[len - 1 - static_cast<size_t>( bit_idx )];
  return c == '1';
}

std::optional<std::string> TraceReader::resolve_signal_name( const std::string& rtl_name ) const
{
  // 1. Exact match in declared signals
  for ( const auto& sig : signals_ )
  {
    if ( sig.name == rtl_name )
    {
      return sig.name;
    }
  }

  // 2. Detect common DUT instance prefix (e.g. "testbench.dut.") from top-level signals
  size_t min_dots = std::string::npos;
  std::string dut_prefix;
  for ( const auto& sig : signals_ )
  {
    size_t dots = 0;
    for ( char c : sig.name )
    {
      if ( c == '.' )
      {
        ++dots;
      }
    }
    if ( dots == 0 )
    {
      dut_prefix.clear();
      break;
    }
    if ( min_dots == std::string::npos || dots < min_dots )
    {
      min_dots = dots;
      const size_t last_dot = sig.name.rfind( '.' );
      dut_prefix = ( last_dot != std::string::npos ) ? sig.name.substr( 0, last_dot + 1 ) : "";
    }
  }
  if ( !dut_prefix.empty() )
  {
    const std::string candidate = dut_prefix + rtl_name;
    for ( const auto& sig : signals_ )
    {
      if ( sig.name == candidate )
      {
        return sig.name;
      }
    }
  }

  // 3. Hierarchical suffix match: "<prefix>.<rtl_name>" (prefer shortest match)
  const std::string suffix = "." + rtl_name;
  std::optional<std::string> best_match;
  for ( const auto& sig : signals_ )
  {
    if ( sig.name.size() > suffix.size() &&
         sig.name.compare( sig.name.size() - suffix.size(), suffix.size(), suffix ) == 0 )
    {
      if ( !best_match.has_value() || sig.name.size() < best_match->size() )
      {
        best_match = sig.name;
      }
    }
  }
  if ( best_match.has_value() )
  {
    return best_match;
  }

  // 4. Fallback: inspect first cycle keys if header was omitted
  if ( !cycles_.empty() )
  {
    const auto& vals = cycles_.front().values;
    if ( vals.count( rtl_name ) > 0 )
    {
      return rtl_name;
    }
    for ( const auto& kv : vals )
    {
      const std::string& key = kv.first;
      if ( key.size() > suffix.size() &&
           key.compare( key.size() - suffix.size(), suffix.size(), suffix ) == 0 )
      {
        if ( !best_match.has_value() || key.size() < best_match->size() )
        {
          best_match = key;
        }
      }
    }
    if ( best_match.has_value() )
    {
      return best_match;
    }
  }

  return std::nullopt;
}

} /* namespace fullvision */
