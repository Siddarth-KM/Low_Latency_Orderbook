#pragma once
// Nasdaq TotalView-ITCH 5.0: decoded messages and a zero-copy parser.
// Wire format: each message is preceded by a 2-byte big-endian length; all fields are
// big-endian and unaligned. Offsets follow the published specification.
#include <bit>
#include <cstring>

#include "ob/types.hpp"

namespace itch {

using ob::OrderId;
using ob::Px;
using ob::Qty;
using ob::Side;

template <class T>
OB_INLINE T load_be(const unsigned char* p) noexcept {
  T v;
  std::memcpy(&v, p, sizeof v);
  if constexpr (sizeof(T) == 8) return __builtin_bswap64(v);
  else if constexpr (sizeof(T) == 4) return __builtin_bswap32(v);
  else return __builtin_bswap16(v);
}

// Nanoseconds since midnight, stored as a 48-bit integer at offset 5 of every message.
OB_INLINE std::uint64_t timestamp(const unsigned char* m) noexcept { return load_be<std::uint64_t>(m + 3) & 0xFFFFFFFFFFFFull; }
OB_INLINE std::uint16_t locate(const unsigned char* m) noexcept { return load_be<std::uint16_t>(m + 1); }

struct Header {
  std::uint64_t ts;
  std::uint16_t locate;
};
struct System : Header { char code; };
struct Directory : Header { char stock[9]; };
struct TradingAction : Header { char state; };          // H halted, P paused, Q quotation only, T trading
struct Add : Header { OrderId ref; Side side; Qty qty; Px px; };
struct Execute : Header { OrderId ref; Qty qty; std::uint64_t match; };
struct ExecutePx : Header { OrderId ref; Qty qty; std::uint64_t match; bool printable; Px px; };
struct Reduce : Header { OrderId ref; Qty qty; };       // partial cancel
struct Delete : Header { OrderId ref; };
struct Replace : Header { OrderId ref; OrderId new_ref; Qty qty; Px px; };
struct HiddenTrade : Header { Side side; Qty qty; Px px; };  // execution against a non-displayed order
struct Cross : Header { std::uint64_t qty; Px px; char type; };  // O open, C close, H halt/IPO

// Expected length of each message type we decode, 0 for types that are skipped.
constexpr std::uint16_t message_length(char type) noexcept {
  switch (type) {
    case 'S': return 12;
    case 'R': return 39;
    case 'H': return 25;
    case 'A': return 36;
    case 'F': return 40;
    case 'E': return 31;
    case 'C': return 36;
    case 'X': return 23;
    case 'D': return 19;
    case 'U': return 35;
    case 'P': return 44;
    case 'Q': return 40;
    default: return 0;
  }
}

// Decodes one message body and calls h.on(T). Handlers must accept every type above.
template <class Handler>
OB_INLINE void dispatch(const unsigned char* m, Handler& h) {
  const Header hd{timestamp(m), locate(m)};
  const auto side = [](unsigned char c) { return c == 'B' ? Side::Buy : Side::Sell; };
  const auto u32 = [m](int o) { return load_be<std::uint32_t>(m + o); };
  const auto u64 = [m](int o) { return load_be<std::uint64_t>(m + o); };
  switch (static_cast<char>(m[0])) {
    case 'A':
    case 'F': return h.on(Add{hd, u64(11), side(m[19]), u32(20), static_cast<Px>(u32(32))});
    case 'D': return h.on(Delete{hd, u64(11)});
    case 'U': return h.on(Replace{hd, u64(11), u64(19), u32(27), static_cast<Px>(u32(31))});
    case 'E': return h.on(Execute{hd, u64(11), u32(19), u64(23)});
    case 'X': return h.on(Reduce{hd, u64(11), u32(19)});
    case 'C': return h.on(ExecutePx{hd, u64(11), u32(19), u64(23), m[31] == 'Y', static_cast<Px>(u32(32))});
    case 'P': return h.on(HiddenTrade{hd, side(m[19]), u32(20), static_cast<Px>(u32(32))});
    case 'Q': return h.on(Cross{hd, u64(11), static_cast<Px>(u32(27)), static_cast<char>(m[39])});
    case 'S': return h.on(System{hd, static_cast<char>(m[11])});
    case 'H': return h.on(TradingAction{hd, static_cast<char>(m[19])});
    case 'R': {
      Directory d{hd, {}};
      std::memcpy(d.stock, m + 11, 8);
      for (int i = 7; i >= 0 && d.stock[i] == ' '; --i) d.stock[i] = 0;
      return h.on(d);
    }
    default: return;
  }
}

struct ParseResult {
  const unsigned char* next;   // first byte not consumed (start of a truncated message, or end)
  std::uint64_t messages = 0;
  std::uint64_t bad_length = 0;
};

// Walks framed messages in [p, end). Messages whose length disagrees with the spec are skipped.
template <class Handler>
ParseResult parse(const unsigned char* p, const unsigned char* end, Handler& h) {
  ParseResult r{p};
  while (end - r.next >= 2) {
    const std::uint16_t len = load_be<std::uint16_t>(r.next);
    if (end - r.next < 2 + len) break;
    const unsigned char* m = r.next + 2;
    if (len != 0) {
      const std::uint16_t want = message_length(static_cast<char>(m[0]));
      if (want == len) dispatch(m, h);
      else if (want != 0) ++r.bad_length;
    }
    r.next = m + len;
    ++r.messages;
  }
  return r;
}

}  // namespace itch
