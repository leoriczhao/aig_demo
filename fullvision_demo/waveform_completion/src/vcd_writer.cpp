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
  \file vcd_writer.cpp
  \brief VCD waveform writer implementation
*/

#include "vcd_writer.hpp"

#include <ctime>
#include <iostream>
#include <map>

namespace fullvision
{

namespace
{

struct ScopeNode
{
  std::vector<std::pair<std::string, const VCDSignalDecl*>> vars;
  std::map<std::string, ScopeNode> children;
};

void insert_signal_into_tree( ScopeNode& root, const VCDSignalDecl& decl )
{
  ScopeNode* cur = &root;
  size_t pos = 0;
  while ( true )
  {
    const size_t dot = decl.name.find( '.', pos );
    if ( dot == std::string::npos )
    {
      cur->vars.emplace_back( decl.name.substr( pos ), &decl );
      break;
    }
    const std::string seg = decl.name.substr( pos, dot - pos );
    if ( !seg.empty() )
    {
      cur = &cur->children[seg];
    }
    pos = dot + 1;
  }
}

void write_scope_tree( std::ofstream& out, const std::string& name, const ScopeNode& node )
{
  out << "$scope module " << name << " $end\n";
  for ( const auto& kv : node.vars )
  {
    out << "$var wire " << kv.second->width << " " << kv.second->id << " " << kv.first << " $end\n";
  }
  for ( const auto& child : node.children )
  {
    write_scope_tree( out, child.first, child.second );
  }
  out << "$upscope $end\n";
}

} /* namespace */

bool VCDWriter::open( const std::string& filename )
{
  out_.open( filename );
  if ( !out_.is_open() )
  {
    std::cerr << "Error: cannot open output VCD file: " << filename << "\n";
    return false;
  }
  signals_.clear();
  header_written_ = false;
  return true;
}

void VCDWriter::close()
{
  if ( out_.is_open() )
  {
    out_.flush();
    out_.close();
  }
}

void VCDWriter::add_signal( const std::string& name, int width )
{
  VCDSignalDecl decl;
  decl.name = name;
  decl.width = ( width > 0 ) ? width : 1;
  decl.id = make_vcd_id( signals_.size() );
  signals_.push_back( std::move( decl ) );
}

void VCDWriter::write_header( const std::string& scope_name, const std::string& timescale )
{
  if ( !out_.is_open() || header_written_ )
  {
    return;
  }

  std::time_t now = std::time( nullptr );
  char time_buf[64] = { 0 };
  if ( std::tm* local_tm = std::localtime( &now ) )
  {
    std::strftime( time_buf, sizeof( time_buf ), "%a %b %d %H:%M:%S %Y", local_tm );
  }

  out_ << "$date\n";
  out_ << "   " << time_buf << "\n";
  out_ << "$end\n";
  out_ << "$version\n";
  out_ << "   FullVision Demo 1.0\n";
  out_ << "$end\n";
  out_ << "$timescale " << timescale << " $end\n";

  ScopeNode root;
  for ( const auto& sig : signals_ )
  {
    insert_signal_into_tree( root, sig );
  }
  write_scope_tree( out_, scope_name, root );

  out_ << "$enddefinitions $end\n";
  header_written_ = true;
}

void VCDWriter::write_cycle(
    uint64_t timestamp,
    const std::unordered_map<std::string, std::string>& values )
{
  if ( !out_.is_open() || !header_written_ )
  {
    return;
  }

  out_ << "#" << timestamp << "\n";
  for ( const auto& sig : signals_ )
  {
    auto it = values.find( sig.name );
    if ( it == values.end() )
    {
      continue;
    }

    const std::string& val = it->second;
    if ( sig.width == 1 )
    {
      const char bit = val.empty() ? '0' : val.back();
      out_ << bit << sig.id << "\n";
    }
    else
    {
      out_ << "b" << val << " " << sig.id << "\n";
    }
  }
}

std::string VCDWriter::make_vcd_id( size_t index )
{
  // Printable ASCII range '!' (33) through '~' (126): 94 symbols
  constexpr size_t BASE = 94;
  std::string id;
  size_t n = index;
  do
  {
    id.push_back( static_cast<char>( '!' + ( n % BASE ) ) );
    n = n / BASE;
    if ( n == 0 )
    {
      break;
    }
    --n;
  } while ( true );
  return id;
}

} /* namespace fullvision */
