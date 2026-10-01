// Edge-case tests for both order books, the parser, the output sink and the
// slab pool. The doctest main is defined in test_matching_engine.cpp.
#include <unistd.h>

#include <array>
#include <cstdint>
#include <initializer_list>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "baseline/order_book.hpp"
#include "common/input_parser.hpp"
#include "common/output_sink.hpp"
#include "common/types.hpp"
#include "containers/flat_hash_map.hpp"
#include "containers/std_map_ladder.hpp"
#include "doctest.h"
#include "engine/matching_engine.hpp"
#include "memory/slab_pool.hpp"
#include "optimised_book/optimised_order_book.hpp"
#include "test_support.hpp"

namespace {

using namespace me;

// Records every event as the exact text line the real sink would print, so
// expectations can be written in the wire format of the specification.
class LineSink {
 public:
  void on_trade(Quantity quantity, Price price) {
    lines_.push_back("2," + std::to_string(quantity) + "," + format_price(price));
  }

  void on_order_fully_filled(OrderId order_id) {
    lines_.push_back("3," + std::to_string(order_id));
  }

  void on_order_partially_filled(OrderId order_id, Quantity remaining) {
    lines_.push_back("4," + std::to_string(order_id) + "," + std::to_string(remaining));
  }

  void flush() {}

  [[nodiscard]] const std::vector<std::string>& lines() const noexcept { return lines_; }

  void clear() noexcept { lines_.clear(); }

 private:
  std::vector<std::string> lines_;
};

static_assert(OutputSink<LineSink>);

using me::testing::CerrCapture;

// Optimised book with a small pool, so each test starts instantly.
struct SmallBook : OptimisedOrderBook<> {
  SmallBook() : OptimisedOrderBook<>(1024) {}
};

// Optimised book with the std::map price ladder instead of the tick ladder.
using StdMapLadderBookBase =
    OptimisedOrderBook<FlatHashMap<OrderId, SlabPool<OrderNode>::Index>, StdMapLadder>;

struct SmallBookStdMapLadder : StdMapLadderBookBase {
  SmallBookStdMapLadder() : StdMapLadderBookBase(1024) {}
};

// Optimised book with room for only two resting orders, to reach the pool limit.
struct TinyBook : OptimisedOrderBook<> {
  TinyBook() : OptimisedOrderBook<>(2) {}
};

// Sends every order id to the same home bucket, so the order index reaches its
// probe-distance limit (FlatHashMap::kMaxDist) long before the pool is full.
struct CollidingHash {
  [[nodiscard]] constexpr std::uint64_t operator()(std::uint64_t /*key*/) const noexcept {
    return 0;
  }
};

using CollidingIndexBookBase =
    OptimisedOrderBook<FlatHashMap<OrderId, SlabPool<OrderNode>::Index, CollidingHash>>;

struct CollidingIndexBook : CollidingIndexBookBase {
  CollidingIndexBook() : CollidingIndexBookBase(1024) {}
};

// Every book the tests use satisfies what MatchingEngine requires.
static_assert(OrderBookLike<OrderBook>);
static_assert(OrderBookLike<OptimisedOrderBook<>>);
static_assert(OrderBookLike<SmallBook> && OrderBookLike<SmallBookStdMapLadder>);
static_assert(OrderBookLike<TinyBook> && OrderBookLike<CollidingIndexBook>);

template <typename Book>
class Harness {
 public:
  // Feeds lines in order; returns the output lines produced by these lines only.
  std::vector<std::string> feed(std::initializer_list<std::string_view> input) {
    engine_.sink().clear();
    for (const auto line : input) {
      InboundMessage msg;
      if (InputParser::parse_line(line, msg)) {
        engine_.process(msg);
      }
    }
    return engine_.sink().lines();
  }

  [[nodiscard]] const Book& book() const noexcept { return engine_.book(); }

 private:
  MatchingEngine<Book, LineSink> engine_;
};

using Lines = std::vector<std::string>;

std::optional<Price> parse_price_of(std::string_view price_text) {
  InboundMessage msg;
  std::ostringstream err;
  const std::string line = "0,1,0,1," + std::string(price_text);
  if (!InputParser::parse_line(line, msg, err)) {
    return std::nullopt;
  }
  return std::get<AddOrderRequest>(msg).price;
}

bool parses(std::string_view line) {
  InboundMessage msg;
  std::ostringstream err;
  return InputParser::parse_line(line, msg, err);
}

}  // namespace

// ---------------------------------------------------------------------------
// Matching, every book
// ---------------------------------------------------------------------------

TEST_CASE_TEMPLATE("Assignment example produces the exact expected output", Book, OrderBook,
                   SmallBook, SmallBookStdMapLadder) {
  Harness<Book> h;
  CerrCapture err;
  const Lines before =
      h.feed({"0,1000000,1,1,1075", "0,1000001,0,9,1000", "0,1000002,0,30,975",
              "0,1000003,1,10,1050", "0,1000004,0,10,950", "BADMESSAGE", "0,1000005,1,2,1025",
              "0,1000006,0,1,1000", "1,1000004", "0,1000007,1,5,1025"});
  CHECK(before.empty());

  const Lines out = h.feed({"0,1000008,0,3,1050"});
  CHECK(out ==
        Lines{"2,2,1025", "4,1000008,1", "3,1000005", "2,1,1025", "3,1000008", "4,1000007,4"});
  CHECK(err.str() == "Error: invalid or unknown msg_type token 'BADMESSAGE'\n");
}

TEST_CASE_TEMPLATE("Better price is matched first, even when it is newer", Book, OrderBook,
                   SmallBook, SmallBookStdMapLadder) {
  Harness<Book> h;
  h.feed({"0,1,1,5,101", "0,2,1,5,100"});  // 2 is newer but cheaper
  CHECK(h.feed({"0,3,0,5,101"}) == Lines{"2,5,100", "3,3", "3,2"});
  CHECK(h.book().contains(1));
}

TEST_CASE_TEMPLATE("Trades happen at the resting price", Book, OrderBook, SmallBook,
                   SmallBookStdMapLadder) {
  Harness<Book> h;
  h.feed({"0,1,1,5,100"});
  CHECK(h.feed({"0,2,0,5,105"}) == Lines{"2,5,100", "3,2", "3,1"});  // buyer willing to pay 105
  h.feed({"0,3,0,5,90"});
  CHECK(h.feed({"0,4,1,5,80"}) == Lines{"2,5,90", "3,4", "3,3"});  // seller willing to take 80
}

TEST_CASE_TEMPLATE("Equal prices cross, a one-tick gap does not", Book, OrderBook, SmallBook,
                   SmallBookStdMapLadder) {
  Harness<Book> h;
  h.feed({"0,1,1,5,100.01"});
  CHECK(h.feed({"0,2,0,5,100"}).empty());
  CHECK(h.feed({"0,3,0,5,100.01"}) == Lines{"2,5,100.01", "3,3", "3,1"});
  CHECK(h.book().best_bid_price() == Price{1'000'000});  // order 2 still rests at 100
}

TEST_CASE_TEMPLATE("A fully filled aggressive order never rests", Book, OrderBook, SmallBook,
                   SmallBookStdMapLadder) {
  Harness<Book> h;
  h.feed({"0,1,1,10,100"});
  CHECK(h.feed({"0,2,0,4,100"}) == Lines{"2,4,100", "3,2", "4,1,6"});
  CHECK_FALSE(h.book().contains(2));
  CHECK_FALSE(h.book().best_bid_price().has_value());
  CHECK(h.book().contains(1));
}

TEST_CASE_TEMPLATE("Partially filled resting order keeps its place in the queue", Book, OrderBook,
                   SmallBook, SmallBookStdMapLadder) {
  Harness<Book> h;
  h.feed({"0,1,1,10,100", "0,2,1,10,100"});
  CHECK(h.feed({"0,3,0,4,100"}) == Lines{"2,4,100", "3,3", "4,1,6"});
  // Order 1 (6 left) is still ahead of order 2.
  CHECK(h.feed({"0,4,0,8,100"}) == Lines{"2,6,100", "4,4,2", "3,1", "2,2,100", "3,4", "4,2,8"});
}

// ---------------------------------------------------------------------------
// Cancels, every book
// ---------------------------------------------------------------------------

TEST_CASE_TEMPLATE("Cancel in the middle of a queue keeps FIFO order", Book, OrderBook, SmallBook,
                   SmallBookStdMapLadder) {
  Harness<Book> h;
  h.feed({"0,1,1,10,100", "0,2,1,10,100", "0,3,1,10,100", "1,2"});
  CHECK_FALSE(h.book().contains(2));
  CHECK(h.feed({"0,4,0,20,100"}) == Lines{"2,10,100", "4,4,10", "3,1", "2,10,100", "3,4", "3,3"});
}

TEST_CASE_TEMPLATE("Cancel at the head and tail; new orders join behind the new tail", Book,
                   OrderBook, SmallBook, SmallBookStdMapLadder) {
  Harness<Book> h;
  h.feed({"0,1,1,10,100", "0,2,1,10,100", "0,3,1,10,100", "1,1", "1,3", "0,4,1,10,100"});
  CHECK(h.book().peek_best_resting(Side::Sell)->order_id == 2);
  CHECK(h.feed({"0,5,0,20,100"}) == Lines{"2,10,100", "4,5,10", "3,2", "2,10,100", "3,5", "3,4"});
  CHECK_FALSE(h.book().best_ask_price().has_value());
}

TEST_CASE_TEMPLATE("Cancelling the last order of a level removes the level", Book, OrderBook,
                   SmallBook, SmallBookStdMapLadder) {
  Harness<Book> h;
  h.feed({"0,1,1,10,101", "0,2,1,10,102", "1,1"});
  CHECK(h.book().best_ask_price() == Price{1'020'000});
  CHECK(h.feed({"0,3,0,5,101"}).empty());  // the 101 level is gone, so no match
  h.feed({"1,2", "1,3"});
  CHECK_FALSE(h.book().best_bid_price().has_value());
  CHECK_FALSE(h.book().best_ask_price().has_value());
  // A new order at a removed price creates a fresh level.
  h.feed({"0,4,1,7,101"});
  CHECK(h.book().best_ask_price() == Price{1'010'000});
  CHECK(h.book().peek_best_resting(Side::Sell)->quantity == 7);
}

TEST_CASE_TEMPLATE("Cancel removes the remaining quantity of a partially filled order", Book,
                   OrderBook, SmallBook, SmallBookStdMapLadder) {
  Harness<Book> h;
  h.feed({"0,1,1,10,100", "0,2,0,4,100", "1,1"});
  CHECK_FALSE(h.book().contains(1));
  CHECK(h.feed({"0,3,0,5,100"}).empty());
}

TEST_CASE_TEMPLATE("Cancel of filled, cancelled or unknown orders is reported and harmless", Book,
                   OrderBook, SmallBook, SmallBookStdMapLadder) {
  Harness<Book> h;
  CerrCapture err;
  h.feed({"0,1,1,10,100", "0,2,0,10,100"});  // both fully filled
  const Lines out = h.feed({"1,1", "1,2", "0,3,1,5,100", "1,3", "1,3", "1,999"});
  CHECK(out.empty());
  CHECK(err.str() ==
        "Error: cancel for unknown order id 1\n"
        "Error: cancel for unknown order id 2\n"
        "Error: cancel for unknown order id 3\n"
        "Error: cancel for unknown order id 999\n");
}

// ---------------------------------------------------------------------------
// Order ids, every book
// ---------------------------------------------------------------------------

TEST_CASE_TEMPLATE("Duplicate id of a resting order is rejected before matching", Book, OrderBook,
                   SmallBook, SmallBookStdMapLadder) {
  Harness<Book> h;
  CerrCapture err;
  h.feed({"0,1,0,10,100"});
  CHECK(h.feed({"0,1,1,5,100"}).empty());  // would cross order 1 if accepted
  CHECK(err.str() == "Error: duplicate order id 1, order rejected\n");
  CHECK(h.book().peek_best_resting(Side::Buy)->quantity == 10);
  CHECK_FALSE(h.book().best_ask_price().has_value());
}

TEST_CASE_TEMPLATE("An id can be reused once its order has left the book", Book, OrderBook,
                   SmallBook, SmallBookStdMapLadder) {
  Harness<Book> h;
  CerrCapture err;
  h.feed({"0,1,1,10,100", "1,1", "0,1,1,3,100"});  // reuse after cancel
  CHECK(h.feed({"0,2,0,3,100"}) == Lines{"2,3,100", "3,2", "3,1"});
  h.feed({"0,1,0,4,99"});  // reuse after fill
  CHECK(h.book().contains(1));
  CHECK(err.str().empty());
}

// ---------------------------------------------------------------------------
// Optimised book only: pool capacity
// ---------------------------------------------------------------------------

TEST_CASE("Optimised book rejects orders when the pool is full and recovers after a cancel") {
  Harness<TinyBook> h;
  CerrCapture err;
  h.feed({"0,1,0,1,100", "0,2,0,1,99", "0,3,0,1,98"});
  CHECK(err.str() == "Error: order book full, remaining quantity of order 3 rejected\n");
  CHECK_FALSE(h.book().contains(3));
  CHECK(h.book().contains(1));
  CHECK(h.book().contains(2));

  h.feed({"1,2", "0,4,0,1,97"});  // the freed slot is reused
  CHECK(h.book().contains(4));

  // Pool full again (orders 1 and 4): a non-crossing order is rejected...
  h.feed({"0,5,1,1,200"});
  CHECK_FALSE(h.book().contains(5));
  // ...but a crossing order still trades. Filling order 1 frees its slot, so the
  // remainder of order 6 can rest.
  CHECK(h.feed({"0,6,1,3,100"}) == Lines{"2,1,100", "4,6,2", "3,1"});
  CHECK(h.book().contains(6));
  CHECK(h.book().peek_best_resting(Side::Sell)->quantity == 2);
}

TEST_CASE("Optimised book reports the order index's probe limit as its own error") {
  Harness<CollidingIndexBook> h;
  CerrCapture err;
  // All ids share one home bucket: the n-th id needs probe distance n, and
  // kMaxDist (255) is the longest the index records.
  const auto max_dist = static_cast<OrderId>(FlatHashMap<OrderId, std::uint32_t>::kMaxDist);
  for (OrderId id = 1; id <= max_dist; ++id) {
    const std::string line = "0," + std::to_string(id) + ",0,1,100";
    h.feed({line});
  }
  CHECK(err.str().empty());
  CHECK(h.book().contains(max_dist));

  const std::string one_more = "0," + std::to_string(max_dist + 1) + ",0,1,100";
  CHECK(h.feed({one_more}).empty());
  CHECK(err.str() == "Error: order index probe limit reached, remaining quantity of order " +
                         std::to_string(max_dist + 1) + " rejected\n");
  CHECK_FALSE(h.book().contains(max_dist + 1));

  // A cancel shortens the run, so the next order fits again.
  h.feed({"1,1", one_more});
  CHECK(h.book().contains(max_dist + 1));
}

TEST_CASE_TEMPLATE("Orders outside the tick ladder's window match in price order", Book, OrderBook,
                   SmallBook, SmallBookStdMapLadder) {
  Harness<Book> h;
  // The first price (100) places the tick ladder's window at about 47.6..152.4:
  // 200 and 10 are outside it and go to the fallback map.
  h.feed({"0,1,1,5,100", "0,2,1,5,200", "0,3,1,5,10"});
  CHECK(h.book().best_ask_price() == Price{10 * kPriceScale});  // the fallback's best
  CHECK(h.feed({"0,4,0,15,250"}) ==
        Lines{"2,5,10", "4,4,10", "3,3", "2,5,100", "4,4,5", "3,1", "2,5,200", "3,4", "3,2"});
  CHECK_FALSE(h.book().best_ask_price().has_value());

  h.feed({"0,5,0,5,100", "0,6,0,5,300", "0,7,0,5,1"});  // the same on the bid side
  CHECK(h.book().best_bid_price() == Price{300 * kPriceScale});
  CHECK(h.feed({"0,8,1,15,1"}) ==
        Lines{"2,5,300", "4,8,10", "3,6", "2,5,100", "4,8,5", "3,5", "2,5,1", "3,8", "3,7"});
}

// ---------------------------------------------------------------------------
// Parser
// ---------------------------------------------------------------------------

TEST_CASE("Parser converts prices to fixed point") {
  CHECK(parse_price_of("10") == Price{100'000});
  CHECK(parse_price_of("10.5") == Price{105'000});
  CHECK(parse_price_of("10.50") == Price{105'000});
  CHECK(parse_price_of(".5") == Price{5'000});
  CHECK(parse_price_of("10.0001") == Price{100'001});
  CHECK(parse_price_of("0010") == Price{100'000});
  CHECK(parse_price_of("-2.25") == Price{-22'500});
  CHECK(parse_price_of("0") == Price{0});
  CHECK(parse_price_of("1000000000") == Price{1'000'000'000LL * kPriceScale});
}

TEST_CASE("Parser rejects invalid prices") {
  const std::vector<std::string> bad_prices{"",    "abc", "10.",   "1.23456",    "+5",  "1e3",
                                            "--1", "1-0", "1.2.3", "1000000001", " 5x", "-"};
  for (const std::string& bad : bad_prices) {
    CAPTURE(bad);
    CHECK_FALSE(parse_price_of(bad).has_value());
  }
}

TEST_CASE("Parser enforces field ranges and counts") {
  CHECK(parses("0,1,0,4294967295,10"));        // largest accepted quantity
  CHECK_FALSE(parses("0,1,0,4294967296,10"));  // one above
  CHECK_FALSE(parses("0,1,0,0,10"));
  CHECK_FALSE(parses("0,0,0,1,10"));               // order id 0
  CHECK(parses("0,18446744073709551615,0,1,10"));  // largest 64-bit id
  CHECK_FALSE(parses("0,18446744073709551616,0,1,10"));
  CHECK_FALSE(parses("0,1,0,1"));
  CHECK_FALSE(parses("0,1,0,1,10,5"));
  CHECK_FALSE(parses("1"));
  CHECK_FALSE(parses("1,5,6"));
  CHECK_FALSE(parses("1,5,"));
  // Spaces inside the line belong to a field and make it invalid.
  CHECK_FALSE(parses("0, 1,0,10,100"));
  CHECK_FALSE(parses("0,1 ,0,10,100"));
  CHECK_FALSE(parses("0,1,0,10, 100"));
  CHECK_FALSE(parses("1, 5"));
}

TEST_CASE("Parser trims whitespace and CRLF and skips empty lines silently") {
  InboundMessage msg;
  std::ostringstream err;
  REQUIRE(InputParser::parse_line("  0,7,1,3,10.5 \r", msg, err));
  const auto& add = std::get<AddOrderRequest>(msg);
  CHECK(add.order_id == 7);
  CHECK(add.side == Side::Sell);
  CHECK(add.quantity == 3);
  CHECK(add.price == Price{105'000});

  REQUIRE(InputParser::parse_line("1,7\r", msg, err));
  CHECK(std::get<CancelOrderRequest>(msg).order_id == 7);

  CHECK_FALSE(InputParser::parse_line("", msg, err));
  CHECK_FALSE(InputParser::parse_line(" \t\r", msg, err));
  CHECK(err.str().empty());  // empty lines are not errors
}

// ---------------------------------------------------------------------------
// Price formatting and the stdout sink
// ---------------------------------------------------------------------------

TEST_CASE("Prices are printed in their shortest decimal form") {
  CHECK(format_price(10'250'000) == "1025");
  CHECK(format_price(105'000) == "10.5");
  CHECK(format_price(100'001) == "10.0001");
  CHECK(format_price(5'000) == "0.5");
  CHECK(format_price(0) == "0");
  CHECK(format_price(-22'500) == "-2.25");
  CHECK(format_price(-5'000) == "-0.5");
}

TEST_CASE("StdoutSink writes the specification's wire format") {
  std::array<int, 2> fds{};
  REQUIRE(::pipe(fds.data()) == 0);
  {
    StdoutSink sink(fds[1]);
    sink.on_trade(2, 10'250'000);
    sink.on_order_partially_filled(1'000'008, 1);
    sink.on_order_fully_filled(1'000'005);
    sink.on_trade(1, 105'000);
    sink.flush();
    CHECK_FALSE(sink.failed());
  }
  ::close(fds[1]);

  std::string text;
  std::array<char, 256> buf{};
  ssize_t n = 0;
  while ((n = ::read(fds[0], buf.data(), buf.size())) > 0) {
    text.append(buf.data(), static_cast<std::size_t>(n));
  }
  ::close(fds[0]);
  CHECK(text == "2,2,1025\n4,1000008,1\n3,1000005\n2,1,10.5\n");
}

TEST_CASE("StdoutSink writes output larger than its buffer completely and in order") {
  std::array<int, 2> fds{};
  REQUIRE(::pipe(fds.data()) == 0);
  std::string received;
  std::thread reader([&received, fd = fds[0]] {  // a pipe holds less than the output
    std::array<char, 4096> buf{};
    ssize_t n = 0;
    while ((n = ::read(fd, buf.data(), buf.size())) > 0) {
      received.append(buf.data(), static_cast<std::size_t>(n));
    }
  });

  std::string expected;
  {
    StdoutSink sink(fds[1]);
    for (OrderId id = 1; id <= 30'000; ++id) {  // about 250 KB, several buffers
      sink.on_order_fully_filled(id);
      expected += "3," + std::to_string(id) + "\n";
    }
    sink.flush();
    CHECK_FALSE(sink.failed());
  }
  ::close(fds[1]);
  reader.join();
  ::close(fds[0]);
  REQUIRE(expected.size() > 3 * StdoutSink::kBufferSize);
  CHECK(received == expected);
}

TEST_CASE("StdoutSink reports a failed write") {
  CerrCapture err;
  StdoutSink sink(-1);  // invalid file descriptor
  sink.on_order_fully_filled(1);
  sink.flush();
  CHECK(sink.failed());
  CHECK(err.str().find("Error: write to output failed") == 0);
}

// ---------------------------------------------------------------------------
// SlabPool
// ---------------------------------------------------------------------------

TEST_CASE("SlabPool allocates up to capacity and reuses freed slots") {
  struct Item {
    std::uint64_t a;
    std::uint64_t b;
  };

  SlabPool<Item> pool(3);
  CHECK(pool.empty());

  const auto i0 = pool.allocate(Item{1, 2});
  const auto i1 = pool.allocate(Item{3, 4});
  const auto i2 = pool.allocate(Item{5, 6});
  CHECK(pool.full());
  CHECK(pool.size() == 3);
  CHECK(pool.allocate(Item{7, 8}) == kInvalidIndex);

  CHECK(pool[i1].a == 3);
  CHECK(pool[i1].b == 4);

  pool.deallocate(i1);
  CHECK_FALSE(pool.full());
  const auto reused = pool.allocate(Item{9, 10});
  CHECK(reused == i1);  // the most recently freed slot is handed out first
  CHECK(pool[reused].a == 9);
  CHECK(pool[i0].a == 1);  // other slots untouched
  CHECK(pool[i2].a == 5);

  pool.clear();
  CHECK(pool.empty());
  CHECK(pool.size() == 0);
}
