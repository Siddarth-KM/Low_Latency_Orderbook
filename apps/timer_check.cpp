// Stage 0: how much can a single-operation timing be trusted on this machine?
#include <algorithm>
#include <cstdio>
#include <map>
#include <vector>

#include "ob/clock.hpp"

using namespace ob;

template <class F>
std::vector<std::uint64_t> sample(int n, F f) {
  std::vector<std::uint64_t> v(n);
  for (auto& x : v) x = f();
  std::sort(v.begin(), v.end());
  return v;
}

int main(int argc, char** argv) {
  const CpuInfo cpu = pin_to_fast_core(argc > 1 ? std::atoi(argv[1]) : -1);
  const double ghz = calibrate_tsc(500);
  std::printf("logical cpu %d, efficiency class %d (max %d), AC power %d, large pages %d\n", cpu.logical,
              cpu.efficiency_class, cpu.max_class, on_ac_power(), enable_large_pages());
  std::printf("TSC %.4f GHz (%.3f ns/tick)\n", ghz, 1 / ghz);

  const auto raw = sample(2'000'000, [] {
    const auto a = __rdtsc();
    return __rdtsc() - a;
  });
  std::map<std::uint64_t, int> hist;
  for (auto x : raw) ++hist[x];
  std::printf("back-to-back rdtsc deltas (ticks: count):");
  int shown = 0;
  for (auto& [d, c] : hist) if (shown++ < 10) std::printf(" %llu:%d", (unsigned long long)d, c);
  std::printf("\n");

  const auto v = sample(2'000'000, [] {
    const auto a = tsc_begin();
    return tsc_end() - a;
  });
  auto pct = [&](double p) { return double(v[std::size_t(p * double(v.size() - 1))]) / ghz; };
  std::printf("empty timed region: p50 %.1f  p99 %.1f  p99.9 %.1f  p99.99 %.1f  max %.0f ns\n", pct(.5), pct(.99),
              pct(.999), pct(.9999), pct(1));

  if (has_rdpru()) {
    const std::uint64_t a0 = aperf(), t0 = __rdtsc();
    volatile std::uint64_t sink = 0;
    for (int i = 0; i < 200'000'000; ++i) sink = sink + 1;
    const std::uint64_t a1 = aperf(), t1 = __rdtsc();
    std::printf("RDPRU available; core clock under load %.2f GHz\n", double(a1 - a0) / (double(t1 - t0) / ghz));
  } else {
    std::printf("RDPRU not available\n");
  }
}
