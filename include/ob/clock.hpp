#pragma once
// Cycle-level timing plus the process set-up needed to get trustworthy numbers on a laptop:
// pin to one performance core and raise priority.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>
#include <vector>

#include "ob/memory.hpp"
#include "ob/types.hpp"

#include <immintrin.h>
#ifndef _WIN32
#include <pthread.h>
#include <sched.h>
#include <x86intrin.h>
#endif

namespace ob {

// Start: nothing later may begin before the read. Stop: everything earlier has finished.
OB_INLINE std::uint64_t tsc_begin() noexcept {
  _mm_mfence();
  _mm_lfence();
  const std::uint64_t t = __rdtsc();
  _mm_lfence();
  return t;
}
OB_INLINE std::uint64_t tsc_end() noexcept {
  unsigned aux;
  const std::uint64_t t = __rdtscp(&aux);
  _mm_lfence();
  return t;
}

// AMD-only: core clock cycles actually elapsed, readable from user mode.
OB_INLINE std::uint64_t aperf() noexcept {
  std::uint32_t lo, hi;
  __asm__ volatile("lfence\n\t.byte 0x0f,0x01,0xfd\n\tlfence" : "=a"(lo), "=d"(hi) : "c"(1));
  return (std::uint64_t{hi} << 32) | lo;
}
inline bool has_rdpru() noexcept {
  unsigned a, b, c, d;
  __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000000u), "c"(0));
  if (a < 0x80000008u) return false;
  __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000008u), "c"(0));
  return (b >> 4) & 1;
}

// TSC ticks per nanosecond, measured against the OS monotonic clock.
inline double calibrate_tsc(int ms = 200) {
  using clk = std::chrono::steady_clock;
  const auto t0 = clk::now();
  const std::uint64_t c0 = __rdtsc();
  while (clk::now() - t0 < std::chrono::milliseconds(ms)) {}
  const std::uint64_t c1 = __rdtsc();
  const auto t1 = clk::now();
  return double(c1 - c0) / std::chrono::duration<double, std::nano>(t1 - t0).count();
}

struct CpuInfo {
  int logical = -1;
  int efficiency_class = 0;  // higher = faster core
  int max_class = 0;
};

#ifdef _WIN32
// Pins to the second physical core of the highest efficiency class (the first one tends to
// service interrupts). Pass core >= 0 to choose a logical processor explicitly.
inline CpuInfo pin_to_fast_core(int core = -1) {
  CpuInfo info;
  ULONG len = 0;
  GetSystemCpuSetInformation(nullptr, 0, &len, GetCurrentProcess(), 0);
  auto* buf = static_cast<unsigned char*>(HeapAlloc(GetProcessHeap(), 0, len));
  if (buf && GetSystemCpuSetInformation(reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buf), len, &len,
                                        GetCurrentProcess(), 0)) {
    for (int pass = 0; pass < 2; ++pass) {
      int seen = 0;
      for (ULONG off = 0; off < len;) {
        auto* e = reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buf + off);
        off += e->Size;
        const auto& c = e->CpuSet;
        if (pass == 0) {
          if (c.EfficiencyClass > info.max_class) info.max_class = c.EfficiencyClass;
          continue;
        }
        const bool want = core >= 0 ? c.LogicalProcessorIndex == core
                                    : c.EfficiencyClass == info.max_class && c.LogicalProcessorIndex == c.CoreIndex &&
                                          seen++ == 1;
        if (want && info.logical < 0) {
          info.logical = c.LogicalProcessorIndex;
          info.efficiency_class = c.EfficiencyClass;
        }
      }
    }
  }
  if (buf) HeapFree(GetProcessHeap(), 0, buf);
  if (info.logical >= 0) SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR{1} << info.logical);
  SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
  return info;
}

// Large pages need the "Lock pages in memory" right. Returns false if the user lacks it.
inline bool enable_large_pages() {
  HANDLE tok;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok)) return false;
  TOKEN_PRIVILEGES tp{};
  tp.PrivilegeCount = 1;
  tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
  LookupPrivilegeValueW(nullptr, L"SeLockMemoryPrivilege", &tp.Privileges[0].Luid);
  const bool ok = AdjustTokenPrivileges(tok, FALSE, &tp, 0, nullptr, nullptr) && GetLastError() == ERROR_SUCCESS;
  CloseHandle(tok);
  g_use_large_pages = ok;
  return ok;
}

inline bool on_ac_power() {
  SYSTEM_POWER_STATUS s;
  return GetSystemPowerStatus(&s) && s.ACLineStatus == 1;
}

// Keeps every other program off the cores that share an L3 cache with `logical`, by occupying
// their logical processors with waiting threads for as long as the object lives. Without it,
// whatever else the laptop is running replaces this process's data in the shared cache within
// 20 to 80 ms. It stands in for core isolation (isolcpus, cpusets), which Windows lacks.
class CacheReservation {
 public:
  explicit CacheReservation(int logical) {
    if (logical < 0) return;
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationCache, nullptr, &len);
    std::vector<char> buf(len);
    auto* base = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data());
    if (!GetLogicalProcessorInformationEx(RelationCache, base, &len)) return;
    KAFFINITY share = 0;
    for (DWORD i = 0; i < len;) {
      const auto* e = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data() + i);
      if (e->Cache.Level == 3 && (e->Cache.GroupMask.Mask >> logical & 1)) share = e->Cache.GroupMask.Mask;
      i += e->Size;
    }
    share &= ~(KAFFINITY{1} << logical);
    for (int c = 0; c < 64; ++c)
      if (share >> c & 1) threads_.emplace_back([this, c] { hold(c); });
    Sleep(20);
  }
  ~CacheReservation() {
    stop_ = true;
    for (auto& t : threads_) t.join();
  }
  CacheReservation(const CacheReservation&) = delete;
  CacheReservation& operator=(const CacheReservation&) = delete;
  std::size_t held() const noexcept { return threads_.size(); }

 private:
  void hold(int cpu) const noexcept {
    SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR{1} << cpu);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    while (!stop_.load(std::memory_order_relaxed)) {
#if defined(__MWAITX__)
      // A light wait: the thread sharing our core gets all of it, as if this one were absent.
      _mm_monitorx(const_cast<std::atomic<bool>*>(&stop_), 0, 0);
      if (!stop_.load(std::memory_order_relaxed)) _mm_mwaitx(2, 0xF0, 1'000'000);
#else
      _mm_pause();
#endif
    }
  }
  std::atomic<bool> stop_{false};
  std::vector<std::thread> threads_;
};
#else
class CacheReservation {
 public:
  explicit CacheReservation(int) {}
  std::size_t held() const noexcept { return 0; }
};
inline CpuInfo pin_to_fast_core(int core = -1) {
  CpuInfo info;
  info.logical = core >= 0 ? core : 1;
  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(info.logical, &set);
  pthread_setaffinity_np(pthread_self(), sizeof set, &set);
  return info;
}
inline bool enable_large_pages() { return g_use_large_pages = true; }
inline bool on_ac_power() { return true; }
#endif

}  // namespace ob
