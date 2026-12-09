// Stage 0: how much can a single-operation timing be trusted on this machine?
#include <algorithm>
#include <cstdio>
#include <map>
#include <numeric>
#include <random>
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

// Average load-to-use latency of a random pointer chase over `kb` kilobytes.
double chase_ns(std::size_t kb, double ghz) {
  struct alignas(64) Node { Node* next; };
  const std::size_t n = kb * 1024 / sizeof(Node);
  PageBuffer<Node> buf(n);
  std::vector<std::uint32_t> order(n);
  std::iota(order.begin(), order.end(), 0u);
  std::shuffle(order.begin(), order.end(), std::mt19937(1));
  for (std::size_t i = 0; i < n; ++i) buf[order[i]].next = &buf[order[(i + 1) % n]];
  Node* p = &buf[0];
  for (std::size_t i = 0; i < n; ++i) p = p->next;
  const std::size_t hops = 4'000'000;
  const std::uint64_t t0 = tsc_begin();
  for (std::size_t i = 0; i < hops; ++i) p = p->next;
  const std::uint64_t t1 = tsc_end();
  if (!p) std::abort();
  return double(t1 - t0) / ghz / double(hops);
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
  std::printf("pointer chase, ns per load:");
  for (std::size_t kb : {32, 512, 2048, 8192, 14336, 32768, 131072}) std::printf("  %zuKB %.1f", kb, chase_ns(kb, ghz));
  std::printf("\n");
}
