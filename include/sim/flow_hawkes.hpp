#pragma once
// Multivariate Hawkes arrivals with sum-of-exponential kernels and a half-hourly baseline.
#include <cmath>

#include "sim/params.hpp"

namespace sim {

struct Rng {  // splitmix64: tiny, fast, and identical on every platform
  std::uint64_t s;
  std::uint64_t bits() noexcept {
    std::uint64_t z = (s += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
  }
  double uniform() noexcept { return double(bits() >> 11) * 0x1.0p-53; }  // [0, 1)
  double exponential(double rate) noexcept { return -std::log1p(-uniform()) / rate; }
  std::size_t index(std::size_t n) noexcept { return std::size_t(uniform() * double(n)); }
};

class HawkesFlow {
 public:
  explicit HawkesFlow(const Params& p) : p_(&p), nk_(p.betas.size()), state_(kDims * nk_, 0.0) {}

  // Moves the kernel state forward by dt seconds.
  void decay(double dt) noexcept {
    for (std::size_t k = 0; k < nk_; ++k) {
      const double f = std::exp(-p_->betas[k] * dt);
      for (int j = 0; j < kDims; ++j) state_[j * nk_ + k] *= f;
    }
  }
  void excite(int dim) noexcept {
    for (std::size_t k = 0; k < nk_; ++k) state_[dim * nk_ + k] += 1.0;
  }

  // Intensity of each dimension now. The total only falls until the next event, apart from a
  // change of baseline bin, so callers step no further than the bin edge.
  double intensities(double t, double (&lam)[kDims]) const noexcept {
    const int bin = std::min(int(t / kBinSeconds), kBins - 1);
    double total = 0;
    for (int i = 0; i < kDims; ++i) {
      double x = p_->mu[i * kBins + bin];
      for (int j = 0; j < kDims; ++j)
        for (std::size_t k = 0; k < nk_; ++k)
          x += p_->alpha[(i * kDims + j) * nk_ + k] * p_->betas[k] * state_[j * nk_ + k];
      lam[i] = x;
      total += x;
    }
    return total;
  }

 private:
  const Params* p_;
  std::size_t nk_;
  std::vector<double> state_;
};

}  // namespace sim
