/* fullvision_demo: 64-bit word-parallel combinational AIGER simulator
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
  \file word_aig_simulator.hpp
  \brief Read-only flat AIG graph + per-thread 64-bit word-parallel evaluation state
*/

#pragma once

#include <cstdint>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace fullvision
{

struct WordAndGate
{
  uint32_t lhs_node = 0;
  uint32_t rhs0_lit = 0;
  uint32_t rhs1_lit = 0;
};

struct WordAIGGraph
{
  uint32_t max_var = 0;
  uint32_t num_inputs = 0;
  uint32_t num_latches = 0;
  uint32_t num_outputs = 0;
  uint32_t num_ands = 0;
  std::vector<WordAndGate> ands;

  bool load_aag( const std::string& filename )
  {
    std::ifstream in( filename );
    if ( !in.is_open() )
    {
      std::cerr << "Error: cannot open AIGER file: " << filename << "\n";
      return false;
    }

    std::string header;
    if ( !std::getline( in, header ) )
    {
      std::cerr << "Error: empty AIGER file: " << filename << "\n";
      return false;
    }

    std::string magic;
    std::istringstream hss( header );
    if ( !( hss >> magic >> max_var >> num_inputs >> num_latches >> num_outputs >> num_ands ) || magic != "aag" )
    {
      std::cerr << "Error: invalid ASCII AIGER header in " << filename << ": " << header << "\n";
      return false;
    }

    std::string line;
    // Skip inputs, latches, outputs
    const uint32_t skip_lines = num_inputs + num_latches + num_outputs;
    for ( uint32_t i = 0; i < skip_lines; ++i )
    {
      if ( !std::getline( in, line ) )
      {
        std::cerr << "Error: truncated AIGER file: " << filename << "\n";
        return false;
      }
    }

    ands.clear();
    ands.reserve( num_ands );
    for ( uint32_t i = 0; i < num_ands; ++i )
    {
      if ( !std::getline( in, line ) )
      {
        std::cerr << "Error: truncated AND section in " << filename << "\n";
        return false;
      }
      uint32_t lhs = 0;
      uint32_t r0 = 0;
      uint32_t r1 = 0;
      std::istringstream lss( line );
      if ( !( lss >> lhs >> r0 >> r1 ) )
      {
        std::cerr << "Error: malformed AND line in " << filename << ": " << line << "\n";
        return false;
      }
      ands.push_back( WordAndGate{ lhs >> 1, r0, r1 } );
    }

    return true;
  }
};

struct WordAIGState
{
  std::vector<uint64_t> node_words;

  void init( const WordAIGGraph& graph )
  {
    node_words.assign( static_cast<size_t>( graph.max_var ) + 1u, 0ULL );
  }

  void clear_inputs( const WordAIGGraph& graph )
  {
    const uint32_t limit = std::min<uint32_t>( graph.max_var, graph.num_inputs + graph.num_latches );
    for ( uint32_t i = 1; i <= limit; ++i )
    {
      node_words[i] = 0ULL;
    }
    node_words[0] = 0ULL;
  }

  inline void set_node_word( uint32_t node, uint64_t val )
  {
    if ( node > 0 && node < node_words.size() )
    {
      node_words[node] = val;
    }
  }

  inline uint64_t get_node_word( uint32_t node, bool inv ) const
  {
    const uint64_t v = ( node < node_words.size() ) ? node_words[node] : 0ULL;
    return inv ? ~v : v;
  }

  inline uint64_t get_lit_word( uint32_t lit ) const
  {
    const uint64_t v = node_words[lit >> 1];
    return ( lit & 1u ) ? ~v : v;
  }

  inline void evaluate( const WordAIGGraph& graph )
  {
    node_words[0] = 0ULL;
    for ( const auto& g : graph.ands )
    {
      node_words[g.lhs_node] = get_lit_word( g.rhs0_lit ) & get_lit_word( g.rhs1_lit );
    }
  }
};

} /* namespace fullvision */
