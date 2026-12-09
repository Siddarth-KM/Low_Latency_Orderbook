#pragma once
// Core vocabulary types. Prices are integers in 1e-4 dollars (ITCH "Price(4)"), so every
// exchange price is exact. Tick size is a property of each ladder, not of the price type.
#include <cstddef>
#include <cstdint>
#include <limits>

#if defined(_MSC_VER) && !defined(__clang__)
#error "This project targets Clang (Windows) or Clang/GCC (Linux)."
#endif

#define OB_INLINE inline __attribute__((always_inline))
#define OB_NOINLINE __attribute__((noinline))
#define OB_LIKELY(x) __builtin_expect(!!(x), 1)
#define OB_UNLIKELY(x) __builtin_expect(!!(x), 0)

namespace ob {

using OrderId = std::uint64_t;  // 0 is reserved for "no order"
using Px = std::int32_t;        // 1e-4 dollars
using Qty = std::uint32_t;
using Slot = std::uint32_t;     // index into the order pool, 0 is the null slot

inline constexpr Slot kNil = 0;
inline constexpr Px kMaxPx = 2'000'000'000;  // $200,000.0000, the ITCH maximum
inline constexpr Px kNoAsk = std::numeric_limits<Px>::max();
inline constexpr Px kNoBid = -kNoAsk;  // negating a price always gives a valid price key
inline constexpr Qty kMaxQty = 1'000'000;

enum class Side : std::uint8_t { Buy = 0, Sell = 1 };
enum class Tif : std::uint8_t { Day = 0, Ioc = 1, Fok = 2 };
enum class Kind : std::uint8_t { Limit = 0, Stop = 1 };

enum class Reason : std::uint8_t {
  None = 0,
  User,          // cancel requested
  Unfilled,      // market/IOC remainder
  FokUnfilled,   // FOK could not be filled in full
  DuplicateId,
  UnknownId,
  BadPrice,
  BadQty,
  Capacity,      // pool full or level quantity would overflow
};

constexpr Side opposite(Side s) { return s == Side::Buy ? Side::Sell : Side::Buy; }

}  // namespace ob
