#pragma once
// Exact latency histogram in clock ticks. Nothing is dropped: values past the table are kept
// in an overflow list, so percentiles and the maximum are exact.
#include <algorithm>
#include <cstdint>
#include <vector>

namespace ob {

class LatencyHistogram {
 public:
  LatencyHistogram() : bins_(1 << 16) {}

  void add(std::uint64_t ticks) {
    ++n_;
    sum_ += ticks;
    if (ticks < bins_.size()) ++bins_[ticks]; else over_.push_back(ticks);
  }
  void merge(const LatencyHistogram& o) {
    for (std::size_t i = 0; i < bins_.size(); ++i) bins_[i] += o.bins_[i];
    over_.insert(over_.end(), o.over_.begin(), o.over_.end());
    n_ += o.n_;
    sum_ += o.sum_;
  }
  std::uint64_t count() const { return n_; }
  double mean() const { return n_ ? double(sum_) / double(n_) : 0; }

  // Smallest recorded value v such that at least a fraction p of samples are <= v.
  std::uint64_t percentile(double p) const {
    if (n_ == 0) return 0;
    const auto want = std::max<std::uint64_t>(1, std::uint64_t(p * double(n_) + 0.9999999));
    std::uint64_t seen = 0;
    for (std::size_t i = 0; i < bins_.size(); ++i)
      if ((seen += bins_[i]) >= want) return i;
    auto v = over_;
    std::sort(v.begin(), v.end());
    return v[std::size_t(want - seen - 1)];
  }
  // Fraction of samples that took at most `ticks`.
  double fraction_within(double ticks) const {
    std::uint64_t seen = 0;
    for (std::size_t i = 0; i < bins_.size() && double(i) <= ticks; ++i) seen += bins_[i];
    return n_ ? double(seen) / double(n_) : 0;
  }
  const std::vector<std::uint64_t>& bins() const { return bins_; }
  const std::vector<std::uint64_t>& overflow() const { return over_; }

 private:
  std::vector<std::uint64_t> bins_;
  std::vector<std::uint64_t> over_;
  std::uint64_t n_ = 0, sum_ = 0;
};

}  // namespace ob
