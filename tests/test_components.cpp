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

template <SimdLevel L, std::uint32_t kHotSets, std::uint64_t kStride>
struct MapCase {
  using Map = TieredIdMap<L>;
  static constexpr std::uint32_t hot_sets = kHotSets;
  static constexpr std::uint64_t stride = kStride;
};
template <class T>
class IdMapTest : public ::testing::Test {};
// Two hot sets push nearly everything through the demotion queue and the cold table. With so few
// sets the fingerprint is short, so different ids often share a tag in the same line, and the
// full-id check has to tell them apart. Multiples of 2^40 collide even more.
using Maps = ::testing::Types<MapCase<SimdLevel::Scalar, 2, 1>, MapCase<SimdLevel::Scalar, 16, 1ull << 40>
#if defined(__AVX2__)
                              , MapCase<SimdLevel::Avx2, 2, 1>, MapCase<SimdLevel::Avx2, 16, 1ull << 40>
#endif
#if defined(__AVX512BW__) && defined(__AVX512VL__)
                              , MapCase<SimdLevel::Avx512, 2, 1>, MapCase<SimdLevel::Avx512, 16, 1ull << 40>
#endif
                              , MapCase<kMapSimd, 8192, 1>>;
TYPED_TEST_SUITE(IdMapTest, Maps);

TYPED_TEST(IdMapTest, MatchesUnorderedMapUnderChurnAtFullLoad) {
  constexpr std::uint32_t kCap = 2000;
  OrderPool pool(kCap);
  typename TypeParam::Map m(pool, kCap, TypeParam::hot_sets);
  std::unordered_map<OrderId, Slot> ref;
  std::vector<OrderId> live;
  std::mt19937_64 rng(7);
  for (int k = 0; k < 2'000'000; ++k) {
    const bool add = live.size() < kCap && (live.empty() || rng() % 100 < 55);
    if (add) {
      const OrderId id = (rng() % 100'000 + 1) * TypeParam::stride;
      ASSERT_EQ(m.find(id) != kNil, ref.count(id) == 1);
      if (ref.count(id)) continue;
      const Slot s = pool.alloc();
      pool[s].id = id;
      m.insert(id, s);
      ref[id] = s;
      live.push_back(id);
    } else {
      const std::size_t i = rng() % live.size();
      const OrderId id = live[i];
      ASSERT_EQ(m.find(id), ref[id]);
      if (k % 2) ASSERT_EQ(m.erase(id), ref[id]); else m.erase(id, ref[id]);
      ASSERT_EQ(m.find(id), kNil);
      ASSERT_EQ(m.erase(id), kNil);
      pool.free(ref[id]);
      ref.erase(id);
      live[i] = live.back();
      live.pop_back();
    }
  }
  for (auto& [id, s] : ref) ASSERT_EQ(m.find(id), s);
}

// Ids chosen to land in one hot set with one tag, then in one cold line: every lookup must fall
// back on the full id, and the cold table must probe past full lines and recover from erases.
TEST(IdMap, IdenticalFingerprintsStayDistinct) {
  OrderPool pool(500);
  TieredIdMap<> m(pool, 500, 2);
  std::vector<OrderId> same;
  const auto print = [](OrderId id) { return (id * 0x9E3779B97F4A7C15ull) >> 47; };  // 1 set bit + 16 tag bits
  for (OrderId id = 1; same.size() < 120; ++id)
    if (print(id) == print(1)) same.push_back(id);
  std::vector<Slot> slot;
  for (OrderId id : same) {
    slot.push_back(pool.alloc());
    pool[slot.back()].id = id;
    m.insert(id, slot.back());
  }
  for (std::size_t i = 0; i < same.size(); ++i) ASSERT_EQ(m.find(same[i]), slot[i]);
  for (std::size_t i = 0; i < same.size(); i += 2) ASSERT_EQ(m.erase(same[i]), slot[i]);
  for (std::size_t i = 0; i < same.size(); ++i) ASSERT_EQ(m.find(same[i]), i % 2 ? slot[i] : kNil);
  for (std::size_t i = 1; i < same.size(); i += 2) ASSERT_EQ(m.erase(same[i]), slot[i]);
  for (OrderId id : same) ASSERT_EQ(m.find(id), kNil);
}

TEST(Simd, SumsAgreeWithScalarForEveryLengthAndLargeValues) {
  PageBuffer<Level> lv(300);
  std::mt19937 rng(3);
  for (std::size_t i = 0; i < lv.size(); ++i) lv[i] = Level{rng(), rng(), rng() | 0x80000000u, rng()};
  for (std::size_t off = 0; off < 9; ++off)
    for (std::size_t n = 0; n + off <= 280; ++n) {
      const auto want = simd::sum_qty_scalar(&lv[off], n);
#if defined(__AVX2__)
      ASSERT_EQ(simd::sum_qty_avx2(&lv[off], n), want) << n;
#endif
#if defined(__AVX512F__)
      ASSERT_EQ(simd::sum_qty_avx512(&lv[off], n), want) << n;
#endif
    }
}
