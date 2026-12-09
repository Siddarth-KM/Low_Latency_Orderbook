#pragma once
// Zero-initialised, page-aligned buffers with optional large pages. Everything the hot path
// touches is allocated through this at start-up.
#include <cstddef>
#include <cstdint>
#include <new>
#include <type_traits>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#endif

namespace ob {

// Process-wide switch, set once before any allocation.
inline bool g_use_large_pages = false;

namespace detail {
struct Mapping {
  void* ptr = nullptr;
  std::size_t bytes = 0;
  bool large = false;
};

inline Mapping map_pages(std::size_t bytes) {
  Mapping m;
#ifdef _WIN32
  if (g_use_large_pages) {
    const std::size_t lp = GetLargePageMinimum();
    if (lp != 0 && bytes >= lp) {
      const std::size_t rounded = (bytes + lp - 1) / lp * lp;
      m.ptr = VirtualAlloc(nullptr, rounded, MEM_RESERVE | MEM_COMMIT | MEM_LARGE_PAGES, PAGE_READWRITE);
      if (m.ptr) {
        m.bytes = rounded;
        m.large = true;
        return m;
      }
    }
  }
  m.ptr = VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
  m.ptr = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (m.ptr == MAP_FAILED) m.ptr = nullptr;
  if (m.ptr && g_use_large_pages) m.large = madvise(m.ptr, bytes, MADV_HUGEPAGE) == 0;
#endif
  if (!m.ptr) throw std::bad_alloc{};
  m.bytes = bytes;
  return m;
}

inline void unmap_pages(const Mapping& m) noexcept {
  if (!m.ptr) return;
#ifdef _WIN32
  VirtualFree(m.ptr, 0, MEM_RELEASE);
#else
  munmap(m.ptr, m.bytes);
#endif
}
}  // namespace detail

template <class T>
class PageBuffer {
  static_assert(std::is_trivially_destructible_v<T>);

 public:
  PageBuffer() = default;
  explicit PageBuffer(std::size_t n) : map_(detail::map_pages(n * sizeof(T))), size_(n) {}
  PageBuffer(PageBuffer&& o) noexcept : map_(std::exchange(o.map_, {})), size_(std::exchange(o.size_, 0)) {}
  PageBuffer& operator=(PageBuffer&& o) noexcept {
    if (this != &o) {
      detail::unmap_pages(map_);
      map_ = std::exchange(o.map_, {});
      size_ = std::exchange(o.size_, 0);
    }
    return *this;
  }
  PageBuffer(const PageBuffer&) = delete;
  PageBuffer& operator=(const PageBuffer&) = delete;
  ~PageBuffer() { detail::unmap_pages(map_); }

  T* data() noexcept { return static_cast<T*>(map_.ptr); }
  const T* data() const noexcept { return static_cast<const T*>(map_.ptr); }
  T& operator[](std::size_t i) noexcept { return data()[i]; }
  const T& operator[](std::size_t i) const noexcept { return data()[i]; }
  std::size_t size() const noexcept { return size_; }
  bool large_pages() const noexcept { return map_.large; }

  // Fault every page in now so the first use on the hot path does not.
  void prefault() noexcept {
    auto* p = static_cast<volatile unsigned char*>(map_.ptr);
    for (std::size_t i = 0; i < map_.bytes; i += 4096) p[i] = p[i];
  }

 private:
  detail::Mapping map_{};
  std::size_t size_ = 0;
};

}  // namespace ob
