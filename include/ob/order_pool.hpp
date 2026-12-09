#pragma once
// Fixed-capacity pool of 32-byte order nodes. Slots are recycled last-in-first-out so a new
// order usually lands on a cache line that was touched recently.
#include "ob/memory.hpp"
#include "ob/types.hpp"

namespace ob {

struct alignas(32) Order {
  OrderId id;
  Qty qty;      // open quantity
  Px px;        // limit price, or trigger price for a stop
  Slot prev;    // towards the front of the queue
  Slot next;    // towards the back; doubles as the free-list link
  std::uint32_t owner;
  std::uint16_t symbol;
  Side side;
  Kind kind;
};
static_assert(sizeof(Order) == 32);

class OrderPool {
 public:
  explicit OrderPool(std::uint32_t capacity) : nodes_(std::size_t{capacity} + 1), capacity_(capacity) {}

  OB_INLINE bool full() const noexcept { return live_ == capacity_; }
  std::uint32_t live() const noexcept { return live_; }
  std::uint32_t capacity() const noexcept { return capacity_; }

  // Caller checks full() first.
  OB_INLINE Slot alloc() noexcept {
    ++live_;
    if (OB_LIKELY(free_ != kNil)) {
      const Slot s = free_;
      free_ = nodes_[s].next;
      prefetch(free_);  // the next slot may have been freed long ago; fetch it before it is needed
      return s;
    }
    prefetch(high_water_ + 2 <= capacity_ ? high_water_ + 2 : 0);
    return ++high_water_;
  }

  OB_INLINE void free(Slot s) noexcept {
    nodes_[s].next = free_;
    free_ = s;
    --live_;
  }

  OB_INLINE Order& operator[](Slot s) noexcept { return nodes_[s]; }
  OB_INLINE const Order& operator[](Slot s) const noexcept { return nodes_[s]; }
  OB_INLINE void prefetch(Slot s) const noexcept { __builtin_prefetch(nodes_.data() + s, 1, 3); }
  void prefault() noexcept { nodes_.prefault(); }

 private:
  PageBuffer<Order> nodes_;
  Slot free_ = kNil;
  Slot high_water_ = 0;  // slots 1..high_water_ have been handed out at least once
  std::uint32_t live_ = 0;
  std::uint32_t capacity_;
};

}  // namespace ob
