/* fullvision_demo: Compact 64-tick block-transposed state / PI binary format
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
  \file fvstate.hpp
  \brief Header-only reader/writer for 64-tick block-transposed .fvstate / .fvpi files
*/

#pragma once

#include <cstdint>
#include <cstring>
#include <fstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace fullvision
{

struct FvStateSignalEntry
{
  std::string name;
  uint32_t width = 1;
  uint32_t bit_offset = 0;
};

struct FvStateFile
{
  static constexpr uint32_t FORMAT_VERSION = 1;
  static constexpr uint32_t GLOBAL_PI_FPGA_ID = 0xFFFFFFFFu;

  uint32_t fpga_id = 0;
  uint32_t window_id = 0;
  uint32_t num_frames = 0;
  uint32_t num_bits = 0;
  std::vector<FvStateSignalEntry> signals;
  std::vector<uint64_t> timestamps;

  // Block-transposed 64-tick words:
  // block b (0..num_blocks()-1), bit lane i (0..num_bits-1) is at:
  //   words[b * num_bits + i]
  // Bit t (0..63) of that word holds frame (b * 64 + t), bit i.
  std::vector<uint64_t> words;

  std::unordered_map<std::string, uint32_t> name_to_index;

  uint32_t num_blocks() const
  {
    return ( num_frames + 63u ) / 64u;
  }

  uint64_t bit_lane( uint32_t block_idx, uint32_t bit_idx ) const
  {
    return words[static_cast<size_t>( block_idx ) * num_bits + bit_idx];
  }

  void set_bit( uint32_t frame_idx, uint32_t bit_idx, bool val )
  {
    if ( !val )
    {
      return;
    }
    const uint32_t blk = frame_idx / 64u;
    const uint32_t lane = frame_idx % 64u;
    words[static_cast<size_t>( blk ) * num_bits + bit_idx] |= ( 1ULL << lane );
  }

  void rebuild_index()
  {
    name_to_index.clear();
    name_to_index.reserve( signals.size() );
    for ( uint32_t i = 0; i < signals.size(); ++i )
    {
      name_to_index[signals[i].name] = i;
    }
  }

  bool write( const std::string& path ) const
  {
    std::ofstream out( path, std::ios::binary );
    if ( !out.is_open() )
    {
      return false;
    }

    const char magic[4] = { 'F', 'V', 'S', 'T' };
    const uint32_t version = FORMAT_VERSION;
    const uint32_t num_sigs = static_cast<uint32_t>( signals.size() );

    out.write( magic, 4 );
    out.write( reinterpret_cast<const char*>( &version ), sizeof( version ) );
    out.write( reinterpret_cast<const char*>( &fpga_id ), sizeof( fpga_id ) );
    out.write( reinterpret_cast<const char*>( &window_id ), sizeof( window_id ) );
    out.write( reinterpret_cast<const char*>( &num_frames ), sizeof( num_frames ) );
    out.write( reinterpret_cast<const char*>( &num_bits ), sizeof( num_bits ) );
    out.write( reinterpret_cast<const char*>( &num_sigs ), sizeof( num_sigs ) );

    for ( const auto& s : signals )
    {
      const uint32_t nlen = static_cast<uint32_t>( s.name.size() );
      out.write( reinterpret_cast<const char*>( &nlen ), sizeof( nlen ) );
      if ( nlen > 0 )
      {
        out.write( s.name.data(), nlen );
      }
      out.write( reinterpret_cast<const char*>( &s.width ), sizeof( s.width ) );
      out.write( reinterpret_cast<const char*>( &s.bit_offset ), sizeof( s.bit_offset ) );
    }

    if ( !timestamps.empty() )
    {
      out.write( reinterpret_cast<const char*>( timestamps.data() ),
                 static_cast<std::streamsize>( timestamps.size() * sizeof( uint64_t ) ) );
    }

    if ( !words.empty() )
    {
      out.write( reinterpret_cast<const char*>( words.data() ),
                 static_cast<std::streamsize>( words.size() * sizeof( uint64_t ) ) );
    }

    return out.good();
  }

  bool read( const std::string& path )
  {
    std::ifstream in( path, std::ios::binary );
    if ( !in.is_open() )
    {
      return false;
    }

    char magic[4] = { 0 };
    uint32_t version = 0;
    uint32_t num_sigs = 0;
    in.read( magic, 4 );
    if ( std::memcmp( magic, "FVST", 4 ) != 0 )
    {
      return false;
    }
    in.read( reinterpret_cast<char*>( &version ), sizeof( version ) );
    if ( version != FORMAT_VERSION )
    {
      return false;
    }
    in.read( reinterpret_cast<char*>( &fpga_id ), sizeof( fpga_id ) );
    in.read( reinterpret_cast<char*>( &window_id ), sizeof( window_id ) );
    in.read( reinterpret_cast<char*>( &num_frames ), sizeof( num_frames ) );
    in.read( reinterpret_cast<char*>( &num_bits ), sizeof( num_bits ) );
    in.read( reinterpret_cast<char*>( &num_sigs ), sizeof( num_sigs ) );

    signals.clear();
    signals.resize( num_sigs );
    for ( uint32_t i = 0; i < num_sigs; ++i )
    {
      uint32_t nlen = 0;
      in.read( reinterpret_cast<char*>( &nlen ), sizeof( nlen ) );
      signals[i].name.resize( nlen );
      if ( nlen > 0 )
      {
        in.read( &signals[i].name[0], nlen );
      }
      in.read( reinterpret_cast<char*>( &signals[i].width ), sizeof( uint32_t ) );
      in.read( reinterpret_cast<char*>( &signals[i].bit_offset ), sizeof( uint32_t ) );
    }

    timestamps.resize( num_frames );
    if ( num_frames > 0 )
    {
      in.read( reinterpret_cast<char*>( timestamps.data() ),
               static_cast<std::streamsize>( num_frames * sizeof( uint64_t ) ) );
    }

    const size_t total_words = static_cast<size_t>( num_blocks() ) * num_bits;
    words.resize( total_words );
    if ( total_words > 0 )
    {
      in.read( reinterpret_cast<char*>( words.data() ),
               static_cast<std::streamsize>( total_words * sizeof( uint64_t ) ) );
    }

    if ( !in.good() )
    {
      return false;
    }

    rebuild_index();
    return true;
  }
};

} /* namespace fullvision */
