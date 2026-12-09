#pragma once
// Replays ITCH history through the matching engine. Executions that share a symbol, timestamp
// and resting side are treated as one aggressive order and submitted as an IOC; the engine
// must then fill the same resting orders, in the same order, for the same sizes.
//
// Every operation sent to an engine can also be recorded, which gives the latency benchmark a
// real order stream to run.
#include <memory>
#include <vector>

#include "itch/messages.hpp"
#include "ob/matching_engine.hpp"

namespace itch {

using namespace ob;

enum Phase : std::uint8_t { kPre, kRegular, kPost, kHalted, kPhases };
constexpr const char* kPhaseName[] = {"pre-market", "regular", "post-market", "halted"};

struct Session {
  Phase market = kPre;
  std::vector<char> state = std::vector<char>(65536, 'T');
  void on(const System& m) {
    if (m.code == 'Q') market = kRegular;
    if (m.code == 'M') market = kPost;
  }
  void on(const TradingAction& m) { state[m.locate] = m.state; }
  Phase phase(std::uint16_t loc) const { return state[loc] == 'T' ? market : kHalted; }
};

// One recorded engine call.
struct Op {
  enum Type : std::uint8_t { Limit, Cancel, Modify, Replace, Market, Stop };
  OrderId id;
  OrderId new_id;  // Replace only
  Px px;
  Qty qty;
  std::uint16_t symbol;
  Type type;
  Side side;
  Tif tif;
  Phase phase;
  std::uint8_t pad[2];
};
static_assert(sizeof(Op) == 32);

struct Capture {
  std::vector<Event> ev;
  void operator()(const Event& e) { ev.push_back(e); }
};

struct Fill {
  OrderId ref;
  Qty qty;
  Px px;
  bool operator==(const Fill&) const = default;
};

class EngineCheck {
 public:
  struct Symbol {
    Symbol(OrderStore& st, Capture& cap, std::uint16_t loc) : engine(st, cap, config(loc)) {}
    static EngineConfig config(std::uint16_t loc) {
      EngineConfig c;
      c.symbol = loc;
      c.enforce_tick = false;  // history contains sub-penny orders below $1
      return c;
    }
    MatchingEngine<Capture> engine;
    std::vector<Fill> pending;
    std::uint64_t ts = 0;
    Side resting = Side::Buy;
    bool open = true;  // a run of executions may still grow
  };
  struct Result {
    std::uint64_t aggressors = 0, exact = 0, history_broke_priority = 0, engine_differs = 0;
    std::uint64_t fills = 0, shares = 0, multi_level = 0;
  };

  std::vector<Op>* trace = nullptr;  // set before parsing to record every engine call
  OrderStore store{4'000'000};
  Capture cap;
  std::vector<std::unique_ptr<Symbol>> sym = std::vector<std::unique_ptr<Symbol>>(65536);
  Session session;
  Result result[kPhases];
  // Aggressors never rest, so their ids only need to be nonzero and distinct from live orders;
  // bit 62 keeps them clear of ITCH references.
  std::uint64_t crossing_adds = 0, direct = 0, unknown = 0, next_id = 1ull << 62;

  // Would price-time priority produce exactly this run of fills from the current book?
  template <class L>
  bool follows_priority(const L& ladder, const std::vector<Fill>& f) const {
    std::size_t i = 0;
    bool ok = true;
    ladder.for_each([&](Px px, const Level& lv) {
      for (Slot s = lv.head; s != kNil && i < f.size(); s = store.pool[s].next, ++i) {
        const Order& o = store.pool[s];
        const bool last = i + 1 == f.size();
        if (o.id != f[i].ref || (last ? f[i].qty > o.qty : f[i].qty != o.qty)) return ok = false;
      }
      return i < f.size();
    });
    return ok && i == f.size();
  }

  void record(Op::Type t, std::uint16_t loc, OrderId id, OrderId new_id, Side side, Px px, Qty qty, Tif tif = Tif::Day) {
    if (trace) trace->push_back(Op{id, new_id, px, qty, loc, t, side, tif, session.phase(loc), {}});
  }

  void shrink(Symbol& y, OrderId ref, Qty by) {
    const Slot s = store.ids.find(ref);
    if (s == kNil) { ++unknown; return; }
    const Order o = store.pool[s];
    if (by >= o.qty) {
      record(Op::Cancel, o.symbol, ref, 0, o.side, 0, 0);
      y.engine.cancel(ref);
    } else {
      record(Op::Modify, o.symbol, ref, 0, o.side, o.px, o.qty - by);
      y.engine.modify(ref, o.px, o.qty - by);
    }
  }

  void flush(Symbol& y, std::uint16_t loc) {
    if (y.pending.empty()) return;
    Result& r = result[session.phase(loc)];
    ++r.aggressors;
    r.fills += y.pending.size();
    Qty total = 0;
    for (const Fill& f : y.pending) total += f.qty;
    r.shares += total;
    r.multi_level += y.pending.front().px != y.pending.back().px;
    const bool fair = y.resting == Side::Buy ? follows_priority(y.engine.bids(), y.pending)
                                             : follows_priority(y.engine.asks(), y.pending);
    if (!fair) {
      ++r.history_broke_priority;
      for (const Fill& f : y.pending) shrink(y, f.ref, f.qty);
    } else {
      cap.ev.clear();
      record(Op::Limit, loc, next_id, 0, opposite(y.resting), y.pending.back().px, total, Tif::Ioc);
      y.engine.limit(next_id++, opposite(y.resting), y.pending.back().px, total, Tif::Ioc);
      std::vector<Fill> got;
      bool clean = true;
      for (const Event& e : cap.ev) {
        if (e.type == EventType::Trade) got.push_back({e.other, e.qty, e.px});
        else clean &= e.type == EventType::Accept;
      }
      if (clean && got == y.pending) ++r.exact; else ++r.engine_differs;
    }
    y.pending.clear();
  }

  bool would_cross(const Symbol& y, Side side, Px px) const {
    return side == Side::Buy ? px >= y.engine.best_ask() : px <= y.engine.best_bid();
  }

  void on(const Directory& m) { sym[m.locate] = std::make_unique<Symbol>(store, cap, m.locate); }
  void on(const System& m) { session.on(m); }
  void on(const TradingAction& m) { flush(*sym[m.locate], m.locate); session.on(m); }
  void on(const Execute& m) {
    Symbol& y = *sym[m.locate];
    const Slot s = store.ids.find(m.ref);
    if (s == kNil) { ++unknown; return; }
    const Order o = store.pool[s];
    if (!y.pending.empty() && (y.ts != m.ts || y.resting != o.side)) flush(y, m.locate);
    y.ts = m.ts;
    y.resting = o.side;
    y.pending.push_back({m.ref, m.qty, o.px});
  }
  void on(const ExecutePx& m) {
    Symbol& y = begin(m.locate);
    ++direct;
    shrink(y, m.ref, m.qty);
  }
  void on(const Add& m) {
    Symbol& y = begin(m.locate);
    if (would_cross(y, m.side, m.px)) { ++crossing_adds; return; }
    record(Op::Limit, m.locate, m.ref, 0, m.side, m.px, m.qty);
    y.engine.limit(m.ref, m.side, m.px, m.qty);
  }
  void on(const Reduce& m) { shrink(begin(m.locate), m.ref, m.qty); }
  void on(const Delete& m) {
    Symbol& y = begin(m.locate);
    const Slot s = store.ids.find(m.ref);
    if (s == kNil) { ++unknown; return; }
    record(Op::Cancel, m.locate, m.ref, 0, store.pool[s].side, 0, 0);
    y.engine.cancel(m.ref);
  }
  void on(const Replace& m) {
    Symbol& y = begin(m.locate);
    const Slot s = store.ids.find(m.ref);
    if (s == kNil) { ++unknown; return; }
    const Side side = store.pool[s].side;
    if (would_cross(y, side, m.px)) {
      ++crossing_adds;
      record(Op::Cancel, m.locate, m.ref, 0, side, 0, 0);
      y.engine.cancel(m.ref);
      return;
    }
    record(Op::Replace, m.locate, m.ref, m.new_ref, side, m.px, m.qty);
    y.engine.replace(m.ref, m.new_ref, m.px, m.qty);
  }
  void on(const HiddenTrade&) {}  // hidden liquidity never touches the displayed book
  void on(const Cross&) {}

  Symbol& begin(std::uint16_t loc) {
    cap.ev.clear();
    flush(*sym[loc], loc);
    return *sym[loc];
  }
  void finish() {
    for (std::size_t i = 0; i < sym.size(); ++i) if (sym[i]) flush(*sym[i], std::uint16_t(i));
  }
};

}  // namespace itch
