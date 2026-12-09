#include <gtest/gtest.h>

#include <random>
#include <set>
#include <unordered_map>

#include "ob/bitmap.hpp"
#include "ob/id_map.hpp"
#include "ob/ladder.hpp"

using namespace ob;

TEST(Bitmap, MatchesStdSetAtEverySize) {
  for (std::uint32_t n : {64u, 4096u, 65536u, 262144u}) {
    Bitmap b(n);
    std::set<std::uint32_t> s;
    std::mt19937 rng(n);
    for (int k = 0; k < 200'000; ++k) {
      const std::uint32_t i = rng() % n;
      if (rng() % 2) { b.set(i); s.insert(i); } else { b.clear(i); s.erase(i); }
      const std::uint32_t q = rng() % n;
      auto hi = s.upper_bound(q);
      auto lo = s.lower_bound(q);
      ASSERT_EQ(b.next_above(q), hi == s.end() ? -1 : int(*hi));
      ASSERT_EQ(b.next_below(q), lo == s.begin() ? -1 : int(*std::prev(lo)));
      ASSERT_EQ(b.lowest(), s.empty() ? -1 : int(*s.begin()));
      ASSERT_EQ(b.highest(), s.empty() ? -1 : int(*s.rbegin()));
    }
  }
}

template <class T>
class IdMapTest : public ::testing::Test {};
template <SimdLevel L>
struct SmallTiered : TieredIdMap<L> {
  explicit SmallTiered(std::uint32_t n) : TieredIdMap<L>(n, 16) {}
};
using Maps = ::testing::Types<BasicIdMap<SimdLevel::Scalar>, SmallTiered<SimdLevel::Scalar>
#if defined(__AVX2__)
                              , BasicIdMap<SimdLevel::Avx2>, SmallTiered<SimdLevel::Avx2>
#endif
#if defined(__AVX512F__)
                              , BasicIdMap<SimdLevel::Avx512>, SmallTiered<SimdLevel::Avx512>
#endif
                              >;
TYPED_TEST_SUITE(IdMapTest, Maps);

TYPED_TEST(IdMapTest, MatchesUnorderedMapUnderChurnAtFullLoad) {
  constexpr std::uint32_t kCap = 2000;
  TypeParam m(kCap);
  std::unordered_map<OrderId, Slot> ref;
  std::vector<OrderId> live;
  std::mt19937_64 rng(7);
  for (int k = 0; k < 2'000'000; ++k) {
    const bool add = live.size() < kCap && (live.empty() || rng() % 100 < 55);
    if (add) {
      const OrderId id = rng() % 100'000 + 1;
      ASSERT_EQ(m.find(id) != kNil, ref.count(id) == 1);
      if (ref.count(id)) continue;
      const Slot s = Slot(rng() % 1'000'000 + 1);
      m.insert(id, s);
      ref[id] = s;
      live.push_back(id);
    } else {
      const std::size_t i = rng() % live.size();
      const OrderId id = live[i];
      ASSERT_EQ(m.find(id), ref[id]);
      ASSERT_EQ(m.erase(id), ref[id]);
      ASSERT_EQ(m.find(id), kNil);
      ASSERT_EQ(m.erase(id), kNil);
      ref.erase(id);
      live[i] = live.back();
      live.pop_back();
    }
  }
  for (auto& [id, s] : ref) ASSERT_EQ(m.find(id), s);
}

TEST(Simd, SumsAgreeWithScalarForEveryLengthAndLargeValues) {
  PageBuffer<Level> lv(300);
  std::mt19937 rng(3);
  for (std::size_t i = 0; i < lv.size(); ++i) lv[i] = Level{rng(), rng(), rng() | 0x80000000u, rng()};
  for (std::size_t off = 0; off < 9; ++off)
    for (std::size_t n = 0; n + off <= 280; ++n) {
      const auto want = simd::sum_qty_scalar(&lv[off], n);
#if defined(__AVX2__)
      if (off % 2 == 0) { ASSERT_EQ(simd::sum_qty_avx2(&lv[off], n), want) << n; }
#endif
#if defined(__AVX512F__)
      ASSERT_EQ(simd::sum_qty_avx512(&lv[off], n), want) << n;
#endif
    }
}
