#pragma once
// Order-flow parameters written by python/calibrate.py ("name count values..." per line).
#include <array>
#include <fstream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "ob/types.hpp"

namespace sim {

inline constexpr int kDims = 4;       // limit buy, limit sell, aggressive buy, aggressive sell
inline constexpr int kBins = 13;      // half hours in a trading day
inline constexpr int kMaxDist = 100;  // ticks behind the best that the model covers
inline constexpr int kMaxImprove = 5;
inline constexpr int kSpreadBuckets = 5;
inline constexpr double kBinSeconds = 1800.0;

struct Params {
  ob::Px ref_price = 0;
  std::vector<double> betas;
  std::vector<double> mu;     // [dim][bin]
  std::vector<double> alpha;  // [child][parent][kernel]: expected children
  std::vector<double> cancel_hazard, mean_orders, mean_size;  // by distance
  std::vector<double> cancel_scale;                           // by half hour
  std::vector<double> placement;                              // [spread bucket][distance + kMaxImprove]
  std::vector<double> limit_size, aggr_size;                  // equally likely sizes
  double aggr_multi_level = 0, sigma = 0, fill_k = 0, fill_a = 0;

  static Params load(const std::string& path) {
    std::ifstream in(path);
    if (!in) throw std::runtime_error("cannot open " + path);
    std::map<std::string, std::vector<double>> kv;
    for (std::string line; std::getline(in, line);) {
      if (line.empty() || line[0] == '#') continue;
      std::istringstream ss(line);
      std::string name;
      std::size_t n = 0;
      ss >> name >> n;
      std::vector<double> v(n);
      for (double& x : v)
        if (!(ss >> x)) throw std::runtime_error("truncated parameter " + name);
      kv[name] = std::move(v);
    }
    const auto get = [&](const char* name, std::size_t n) {
      const auto it = kv.find(name);
      if (it == kv.end() || (n && it->second.size() != n)) throw std::runtime_error(std::string("missing or misshapen parameter ") + name);
      return it->second;
    };
    Params p;
    p.ref_price = static_cast<ob::Px>(get("ref_price", 1)[0]);
    p.betas = get("betas", 0);
    p.mu = get("mu", kDims * kBins);
    p.alpha = get("alpha", kDims * kDims * p.betas.size());
    p.cancel_hazard = get("cancel_hazard", kMaxDist);
    p.cancel_scale = get("cancel_scale", kBins);
    p.mean_orders = get("mean_orders", kMaxDist);
    p.mean_size = get("mean_size", kMaxDist);
    p.placement = get("placement", kSpreadBuckets * (kMaxImprove + kMaxDist));
    p.limit_size = get("limit_size", 0);
    p.aggr_size = get("aggr_size", 0);
    p.aggr_multi_level = get("aggr_multi_level", 1)[0];
    p.sigma = get("sigma", 1)[0];
    p.fill_k = get("fill_k", 1)[0];
    p.fill_a = get("fill_a", 1)[0];
    return p;
  }
};

}  // namespace sim
