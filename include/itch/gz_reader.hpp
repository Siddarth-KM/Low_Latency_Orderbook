#pragma once
// Streams a gzip file as blocks of whole ITCH messages.
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#include <zlib-ng.h>

#include "itch/messages.hpp"

namespace itch {

class GzReader {
 public:
  explicit GzReader(const std::string& path, std::size_t block = std::size_t{64} << 20)
      : f_(std::fopen(path.c_str(), "rb")), in_(std::size_t{4} << 20), out_(block) {
    if (!f_) throw std::runtime_error("cannot open " + path);
    if (zng_inflateInit2(&z_, 15 + 16) != Z_OK) throw std::runtime_error("inflateInit failed");
  }
  ~GzReader() {
    zng_inflateEnd(&z_);
    if (f_) std::fclose(f_);
  }
  GzReader(const GzReader&) = delete;
  GzReader& operator=(const GzReader&) = delete;

  // Refills the block after moving the caller's unconsumed tail to the front. Returns false
  // once no more data is available. Throws on corruption or a truncated file.
  bool next(const unsigned char* consumed_to) {
    const std::size_t tail = consumed_to ? static_cast<std::size_t>(end() - consumed_to) : 0;
    if (tail) std::memmove(out_.data(), consumed_to, tail);
    size_ = tail;
    if (done_) return false;
    while (size_ < out_.size() && !done_) {
      if (z_.avail_in == 0) {
        z_.next_in = in_.data();
        z_.avail_in = static_cast<std::uint32_t>(std::fread(in_.data(), 1, in_.size(), f_));
        if (z_.avail_in == 0) {
          if (!at_boundary_) throw std::runtime_error("gzip stream is truncated");
          done_ = true;
          break;
        }
      }
      if (at_boundary_) {
        if (started_) zng_inflateReset(&z_);
        started_ = true;
        at_boundary_ = false;
      }
      z_.next_out = out_.data() + size_;
      z_.avail_out = static_cast<std::uint32_t>(out_.size() - size_);
      const int rc = zng_inflate(&z_, Z_NO_FLUSH);
      size_ = static_cast<std::size_t>(z_.next_out - out_.data());
      if (rc == Z_STREAM_END) at_boundary_ = true;  // CRC verified; another member may follow
      else if (rc != Z_OK) throw std::runtime_error("gzip stream is corrupt");
    }
    return size_ > tail;
  }

  const unsigned char* begin() const noexcept { return out_.data(); }
  const unsigned char* end() const noexcept { return out_.data() + size_; }

 private:
  std::FILE* f_;
  zng_stream z_{};
  std::vector<unsigned char> in_, out_;
  std::size_t size_ = 0;
  bool started_ = false, at_boundary_ = true, done_ = false;
};

}  // namespace itch
