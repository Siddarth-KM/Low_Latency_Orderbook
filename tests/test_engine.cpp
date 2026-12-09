// Golden tests: each states one rule of the engine and checks the exact event stream.
#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "ob/matching_engine.hpp"

using namespace ob;

namespace {

struct Log {
  std::vector<std::string> lines;
  void operator()(const Event& e) {
    const std::string id = std::to_string(e.id), q = std::to_string(e.qty), p = std::to_string(e.px / 100);
    switch (e.type) {
      case EventType::Accept: lines.push_back("A" + id); break;
      case EventType::Trade: lines.push_back("T" + id + "x" + std::to_string(e.other) + " " + q + "@" + p); break;
      case EventType::Cancel: lines.push_back("C" + id + " " + q + " r" + std::to_string(int(e.reason))); break;
      case EventType::Modify: lines.push_back("M" + id + " " + q + "@" + p); break;
      case EventType::Reject: lines.push_back("R" + id + " r" + std::to_string(int(e.reason))); break;
      case EventType::Trigger: lines.push_back("S" + id); break;
    }
  }
};

constexpr auto B = Side::Buy;
constexpr auto S = Side::Sell;
constexpr Px px(int cents) { return cents * 100; }

class EngineTest : public ::testing::Test {
 protected:
  EngineTest() : store(1000), eng(store, log, config()) {}
  static EngineConfig config() {
    EngineConfig c;
    c.reference = px(100);
    return c;
  }
  void expect(std::vector<std::string> want) {
    EXPECT_EQ(log.lines, want);
    EXPECT_TRUE(eng.check_invariants());
    log.lines.clear();
  }
  void quiet() { log.lines.clear(); }
  Log log;
  OrderStore store;
  MatchingEngine<Log> eng;
};

TEST_F(EngineTest, FillsInPriceThenTimeOrderAtRestingPrice) {
  eng.limit(1, S, px(102), 10);
  eng.limit(2, S, px(101), 10);
  eng.limit(3, S, px(101), 10);
  quiet();
  eng.limit(4, B, px(103), 25);
  expect({"A4", "T4x2 10@101", "T4x3 10@101", "T4x1 5@102"});
  EXPECT_EQ(eng.best_ask(), px(102));
  EXPECT_EQ(eng.last_trade(), px(102));
}

TEST_F(EngineTest, LimitRemainderRests) {
  eng.limit(1, S, px(100), 5);
  eng.limit(2, B, px(100), 8);
  EXPECT_EQ(eng.best_bid(), px(100));
  EXPECT_EQ(eng.best_ask(), kNoAsk);
  EXPECT_EQ(eng.bids().find(px(100))->qty, 3u);
}

TEST_F(EngineTest, MarketCancelsRemainderAndNeverRests) {
  eng.limit(1, B, px(99), 5);
  quiet();
  eng.market(2, S, 8);
  expect({"A2", "T2x1 5@99", "C2 3 r2"});
  eng.market(3, S, 8);
  expect({"A3", "C3 8 r2"});
}

TEST_F(EngineTest, IocRespectsLimit) {
  eng.limit(1, S, px(100), 5);
  eng.limit(2, S, px(101), 5);
  quiet();
  eng.limit(3, B, px(100), 8, Tif::Ioc);
  expect({"A3", "T3x1 5@100", "C3 3 r2"});
  EXPECT_EQ(eng.best_bid(), kNoBid);
}

TEST_F(EngineTest, FokIsAllOrNothing) {
  eng.limit(1, S, px(100), 5);
  eng.limit(2, S, px(101), 5);
  quiet();
  eng.limit(3, B, px(101), 11, Tif::Fok);
  expect({"A3", "C3 11 r3"});
  eng.limit(4, B, px(100), 6, Tif::Fok);
  expect({"A4", "C4 6 r3"});
  eng.limit(5, B, px(101), 10, Tif::Fok);
  expect({"A5", "T5x1 5@100", "T5x2 5@101"});
  eng.market(6, B, 1, Tif::Fok);
  expect({"A6", "C6 1 r3"});
}

TEST_F(EngineTest, CancelMiddleOfQueueKeepsOrder) {
  for (int i = 1; i <= 3; ++i) eng.limit(i, B, px(100), 10);
  eng.cancel(2);
  quiet();
  eng.market(9, S, 15);
  expect({"A9", "T9x1 10@100", "T9x3 5@100"});
}

TEST_F(EngineTest, ModifyDownKeepsPriorityUpLosesIt) {
  eng.limit(1, B, px(100), 10);
  eng.limit(2, B, px(100), 10);
  eng.modify(1, px(100), 4);
  quiet();
  eng.market(8, S, 5);
  expect({"A8", "T8x1 4@100", "T8x2 1@100"});
  eng.limit(3, B, px(100), 10);
  eng.modify(2, px(100), 20);
  quiet();
  eng.market(9, S, 11);
  expect({"A9", "T9x3 10@100", "T9x2 1@100"});
}

TEST_F(EngineTest, ModifyIntoTheBookTrades) {
  eng.limit(1, S, px(101), 10);
  eng.limit(2, B, px(99), 15);
  quiet();
  eng.modify(2, px(101), 15);
  expect({"M2 15@101", "T2x1 10@101"});
  EXPECT_EQ(eng.best_bid(), px(101));
  eng.limit(3, S, px(105), 5);
  quiet();
  eng.modify(3, px(101), 5);  // fills completely and must disappear
  expect({"M3 5@101", "T3x2 5@101"});
  eng.cancel(3);
  expect({"R3 r5"});
}

TEST_F(EngineTest, ReplaceIsACancelPlusANewOrder) {
  eng.limit(1, B, px(99), 10);
  eng.limit(2, B, px(99), 10);
  eng.limit(3, S, px(101), 4);
  quiet();
  eng.replace(1, 4, px(99), 5);  // smaller, yet it still goes to the back of the queue
  expect({"C1 10 r1", "A4"});
  eng.replace(2, 5, px(101), 6);  // crosses: trades, then the rest stays on the book
  expect({"C2 10 r1", "A5", "T5x3 4@101"});
  EXPECT_EQ(eng.best_bid(), px(101));
  eng.cancel(5);
  expect({"C5 2 r1"});
  eng.cancel(1);
  expect({"R1 r5"});
  EXPECT_EQ(store.pool.live(), 1u);
}

TEST_F(EngineTest, ReplaceThatFillsCompletelyLeavesNothingBehind) {
  eng.limit(1, B, px(99), 10);
  eng.limit(2, S, px(101), 10);
  quiet();
  eng.replace(1, 3, px(101), 10);
  expect({"C1 10 r1", "A3", "T3x2 10@101"});
  EXPECT_EQ(store.pool.live(), 0u);
  eng.cancel(3);
  expect({"R3 r5"});
}

TEST_F(EngineTest, RejectedReplaceLeavesTheOriginalAlone) {
  eng.limit(1, B, px(99), 10);
  eng.limit(2, B, px(98), 10);
  quiet();
  eng.replace(9, 3, px(99), 5);
  eng.replace(1, 3, 1234567, 5);
  eng.replace(1, 3, px(99), 0);
  eng.replace(1, 2, px(99), 5);
  eng.replace(1, 1, px(99), 5);
  expect({"R9 r5", "R3 r6", "R3 r7", "R2 r4", "R1 r4"});
  EXPECT_EQ(eng.bids().find(px(99))->qty, 10u);
}

TEST_F(EngineTest, ReplacedStopStaysAStop) {
  eng.limit(1, S, px(101), 5);
  eng.stop(2, B, px(105), 5);
  eng.stop(3, B, px(106), 5);
  eng.limit(4, S, px(100), 1);
  eng.market(5, B, 1);  // last trade 100
  quiet();
  eng.replace(2, 6, px(104), 3);
  expect({"C2 5 r1", "A6"});
  eng.replace(3, 7, px(100), 2);  // already through its trigger
  expect({"C3 5 r1", "A7", "S7", "T7x1 2@101"});
  EXPECT_EQ(store.pool.live(), 2u);
}

TEST_F(EngineTest, StopsTriggerAfterTheIncomingOrderCompletes) {
  eng.limit(1, S, px(100), 5);
  eng.limit(2, S, px(101), 5);
  eng.limit(3, S, px(102), 5);
  eng.stop(10, B, px(101), 5);
  quiet();
  eng.market(4, B, 5);  // prints 100: no trigger
  expect({"A4", "T4x1 5@100"});
  eng.market(5, B, 5);  // prints 101
  expect({"A5", "T5x2 5@101", "S10", "T10x3 5@102"});
}

TEST_F(EngineTest, StopCascadeRunsInTriggerThenTimeOrder) {
  for (int i = 0; i < 6; ++i) eng.limit(1 + i, B, px(100 - i), 1);
  eng.stop(21, S, px(98), 1);
  eng.stop(22, S, px(99), 1);
  eng.stop(23, S, px(99), 1);
  quiet();
  eng.market(30, S, 2);  // prints 100, 99 -> 22, 23; 22 prints 98 -> 21 queues behind 23
  expect({"A30", "T30x1 1@100", "T30x2 1@99", "S22", "T22x3 1@98", "S23", "T23x4 1@97", "S21", "T21x5 1@96"});
}

TEST_F(EngineTest, StopAlreadyThroughTriggerActivatesOnEntry) {
  eng.limit(1, S, px(100), 5);
  eng.market(2, B, 1);
  quiet();
  eng.stop(3, B, px(99), 2);
  expect({"A3", "S3", "T3x1 2@100"});
  eng.cancel(3);
  expect({"R3 r5"});
}

TEST_F(EngineTest, StopsCanBeCancelledAndModified) {
  eng.limit(1, S, px(100), 5);
  eng.stop(2, B, px(110), 2);
  eng.stop(3, B, px(110), 2);
  eng.cancel(2);
  eng.market(4, B, 1);  // last = 100
  quiet();
  eng.modify(3, px(100), 2);
  expect({"M3 2@100", "S3", "T3x1 2@100"});
}

TEST_F(EngineTest, RejectsBadInput) {
  eng.limit(1, B, px(100), 1);
  quiet();
  eng.limit(1, B, px(100), 1);
  eng.limit(0, B, px(100), 1);
  eng.limit(2, B, px(100) + 1, 1);
  eng.limit(2, B, 0, 1);
  eng.limit(2, B, -px(1), 1);
  eng.limit(2, B, px(100), 0);
  eng.limit(2, B, px(100), kMaxQty + 1);
  eng.cancel(99);
  eng.cancel(0);
  eng.modify(1, px(100), 0);
  expect({"R1 r4", "R0 r4", "R2 r6", "R2 r6", "R2 r6", "R2 r7", "R2 r7", "R99 r5", "R0 r5", "R1 r7"});
}

TEST_F(EngineTest, RejectsWhenPoolIsFull) {
  for (int i = 1; i <= 1000; ++i) eng.limit(i, B, px(100), 1);
  quiet();
  eng.limit(1001, B, px(100), 1);
  expect({"R1001 r8"});
  eng.cancel(500);
  eng.limit(1001, B, px(100), 1);
  EXPECT_EQ(store.pool.live(), 1000u);
}

TEST_F(EngineTest, LevelQuantityOverflowIsRefusedCleanly) {
  OrderStore big(5000);
  Log l;
  MatchingEngine<Log> e(big, l, config());
  for (int i = 1; i <= 4294; ++i) e.limit(i, B, px(100), kMaxQty);
  l.lines.clear();
  e.limit(5000, B, px(100), kMaxQty);
  EXPECT_EQ(l.lines, (std::vector<std::string>{"A5000", "C5000 1000000 r8"}));
  EXPECT_EQ(big.pool.live(), 4294u);
  EXPECT_TRUE(e.check_invariants());
}

TEST_F(EngineTest, FarPricesAreHandledAndMatched) {
  eng.limit(1, S, kMaxPx, 5);  // $200,000 stub quote
  eng.limit(2, S, px(101), 5);
  eng.limit(3, B, px(1), 5);
  eng.limit(4, S, px(150'000), 5);
  quiet();
  eng.market(9, B, 12);
  expect({"A9", "T9x2 5@101", "T9x4 5@150000", "T9x1 2@20000000"});
}

TEST_F(EngineTest, SymbolsSharingAStoreAreIsolated) {
  EngineConfig c = config();
  c.symbol = 1;
  Log l2;
  MatchingEngine<Log> other(store, l2, c);
  eng.limit(1, B, px(100), 5);
  other.cancel(1);
  EXPECT_EQ(l2.lines, std::vector<std::string>{"R1 r5"});
  EXPECT_EQ(eng.best_bid(), px(100));
}

}  // namespace
