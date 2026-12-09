#pragma once
// Engine output. Sinks are template parameters, so reporting an event is an inlined store and
// never a virtual call.
#include <cstring>

#include "ob/memory.hpp"
#include "ob/types.hpp"

namespace ob {

enum class EventType : std::uint8_t { Accept = 1, Trade, Cancel, Modify, Reject, Trigger };

struct Event {
  OrderId id;       // the order this event is about; the aggressor for a trade
  OrderId other;    // resting order for a trade
  Px px;
  Qty qty;
  EventType type;
  Side side;        // side of `id`
  Reason reason;
  std::uint8_t pad[5];

  friend bool operator==(const Event& a, const Event& b) noexcept { return std::memcmp(&a, &b, sizeof a) == 0; }
};
static_assert(sizeof(Event) == 32);

struct NullSink {
  OB_INLINE void operator()(const Event&) noexcept {}
};

// Writes every event into a fixed power-of-two ring.
class RingSink {
 public:
  explicit RingSink(std::uint32_t log2_size) : buf_(std::size_t{1} << log2_size), mask_(buf_.size() - 1) {}
  OB_INLINE void operator()(const Event& e) noexcept { buf_[n_++ & mask_] = e; }
  std::uint64_t count() const noexcept { return n_; }
  const Event& at(std::uint64_t i) const noexcept { return buf_[i & mask_]; }
  void reset() noexcept { n_ = 0; }
  void prefault() noexcept { buf_.prefault(); }

 private:
  PageBuffer<Event> buf_;
  std::uint64_t mask_;
  std::uint64_t n_ = 0;
};

}  // namespace ob
