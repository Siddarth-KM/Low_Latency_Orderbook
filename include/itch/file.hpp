#pragma once
#include <cstdio>
#include <stdexcept>
#include <string>

#include "ob/memory.hpp"

namespace itch {

// Reads a whole (already filtered) ITCH file into memory so replay never waits on the disk.
inline ob::PageBuffer<unsigned char> read_file(const std::string& path) {
  std::FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) throw std::runtime_error("cannot open " + path);
#ifdef _WIN32
  _fseeki64(f, 0, SEEK_END);
  const auto size = static_cast<std::size_t>(_ftelli64(f));
  _fseeki64(f, 0, SEEK_SET);
#else
  fseeko(f, 0, SEEK_END);
  const auto size = static_cast<std::size_t>(ftello(f));
  fseeko(f, 0, SEEK_SET);
#endif
  if (size == 0) { std::fclose(f); throw std::runtime_error("empty file " + path); }
  ob::PageBuffer<unsigned char> buf(size);
  const std::size_t got = std::fread(buf.data(), 1, size, f);
  std::fclose(f);
  if (got != size) throw std::runtime_error("short read on " + path);
  return buf;
}

}  // namespace itch
