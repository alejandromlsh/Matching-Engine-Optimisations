// The doctest runner and main() for unit_tests. Defined in exactly one file;
// every other test file only includes "doctest.h".
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "baseline/order_book.hpp"
#include "common/input_parser.hpp"
#include "common/output_sink.hpp"
#include "common/types.hpp"
#include "containers/std_map_ladder.hpp"
#include "doctest.h"
#include "engine/matching_engine.hpp"
#include "optimised_book/optimised_order_book.hpp"
#include "test_support.hpp"

namespace me {

// Records every outbound event, so tests can check type, id, quantity and price.
class CapturingOutputSink {
 public:
  struct Event {
    OutboundMsgType type;
    OrderId order_id{0};
    Quantity quantity{0};
    Price price{0};
  };

  void on_trade(Quantity quantity, Price price) {
    events_.push_back(Event{
        .type = OutboundMsgType::TradeEvent, .order_id = 0, .quantity = quantity, .price = price});
  }

  void on_order_fully_filled(OrderId order_id) {
    events_.push_back(Event{.type = OutboundMsgType::OrderFullyFilled,
                            .order_id = order_id,
                            .quantity = 0,
                            .price = 0});
  }

  void on_order_partially_filled(OrderId order_id, Quantity remaining_quantity) {
    events_.push_back(Event{.type = OutboundMsgType::OrderPartiallyFilled,
                            .order_id = order_id,
                            .quantity = remaining_quantity,
                            .price = 0});
  }

  void flush() {}

  [[nodiscard]] const std::vector<Event>& events() const noexcept { return events_; }

  void clear() noexcept { events_.clear(); }

 private:
  std::vector<Event> events_;
};

// Parses one line and, if it is valid, feeds it to the engine.
template <typename MatchingEngine>
void feed_line(MatchingEngine& engine, std::string_view line, std::ostream& err = std::cerr) {
  InboundMessage msg;
  if (InputParser::parse_line(line, msg, err)) {
    engine.process(msg);
  }
}

// Test-only: same book with a small pool, so each test case starts instantly.
struct SmallOptimisedBook : me::OptimisedOrderBook<> {
  SmallOptimisedBook() : me::OptimisedOrderBook<>(1024) {}
};

// Same, with the std::map price ladder instead of the tick ladder.
using StdMapLadderBookBase =
    me::OptimisedOrderBook<me::FlatHashMap<me::OrderId, me::SlabPool<me::OrderNode>::Index>,
                           me::StdMapLadder>;

struct SmallOptimisedBookStdMapLadder : StdMapLadderBookBase {
  SmallOptimisedBookStdMapLadder() : StdMapLadderBookBase(1024) {}
};

TEST_CASE_TEMPLATE("End-to-end scenarios on every book", Book, me::OrderBook, SmallOptimisedBook,
                   SmallOptimisedBookStdMapLadder) {
  MatchingEngine<Book, CapturingOutputSink> engine;

  SUBCASE("Multi-level sweep: price then time priority, resting price, three messages per match") {
    // Resting sells at two different price levels
    // Price Level 100.50 (two orders for FIFO check):
    feed_line(engine, "0,1001,1,10,100.50");  // First in FIFO
    feed_line(engine, "0,1002,1,20,100.50");  // Second in FIFO
    // Price Level 101.00:
    feed_line(engine, "0,1003,1,30,101.00");

    CHECK(engine.sink().events().empty());  // No crossing liquidity yet

    // Aggressive Buy for 40 shares @ 101.00
    // Should sweep:
    // 1. Order 1001 (10 shares @ 100.50) -> fully fills 1001, 30 remaining on 2001
    // 2. Order 1002 (20 shares @ 100.50) -> fully fills 1002, 10 remaining on 2001
    // 3. Order 1003 (10 shares @ 101.00) -> partially fills 1003 (20 rem), fully fills 2001
    feed_line(engine, "0,2001,0,40,101.00");

    const auto& ev = engine.sink().events();
    // 3 matches * 3 messages = 9 events
    REQUIRE(ev.size() == 9);

    // --- Match 1 (against 1001) ---
    // 1. TradeEvent: executed at RESTING price 100.50 (1005000)
    CHECK(ev[0].type == OutboundMsgType::TradeEvent);
    CHECK(ev[0].quantity == 10);
    CHECK(ev[0].price == 1005000);
    // 2. Aggressive Status (2001 has 30 remaining)
    CHECK(ev[1].type == OutboundMsgType::OrderPartiallyFilled);
    CHECK(ev[1].order_id == 2001);
    CHECK(ev[1].quantity == 30);
    // 3. Resting Status (1001 fully filled)
    CHECK(ev[2].type == OutboundMsgType::OrderFullyFilled);
    CHECK(ev[2].order_id == 1001);

    // --- Match 2 (against 1002) ---
    // 1. TradeEvent: executed at RESTING price 100.50 (1005000)
    CHECK(ev[3].type == OutboundMsgType::TradeEvent);
    CHECK(ev[3].quantity == 20);
    CHECK(ev[3].price == 1005000);
    // 2. Aggressive Status (2001 has 10 remaining)
    CHECK(ev[4].type == OutboundMsgType::OrderPartiallyFilled);
    CHECK(ev[4].order_id == 2001);
    CHECK(ev[4].quantity == 10);
    // 3. Resting Status (1002 fully filled)
    CHECK(ev[5].type == OutboundMsgType::OrderFullyFilled);
    CHECK(ev[5].order_id == 1002);

    // --- Match 3 (against 1003) ---
    // 1. TradeEvent: executed at RESTING price 101.00 (1010000)
    CHECK(ev[6].type == OutboundMsgType::TradeEvent);
    CHECK(ev[6].quantity == 10);
    CHECK(ev[6].price == 1010000);
    // 2. Aggressive Status (2001 fully filled)
    CHECK(ev[7].type == OutboundMsgType::OrderFullyFilled);
    CHECK(ev[7].order_id == 2001);
    // 3. Resting Status (1003 partially filled, 20 left)
    CHECK(ev[8].type == OutboundMsgType::OrderPartiallyFilled);
    CHECK(ev[8].order_id == 1003);
    CHECK(ev[8].quantity == 20);
  }

  SUBCASE("The remainder of an aggressive order rests and is filled later") {
    engine.sink().clear();
    // Resting Sell 10 @ 50.00
    feed_line(engine, "0,501,1,10,50.00");
    // Aggressive Buy 25 @ 50.00 (takes 10, rests 15 @ 50.00)
    feed_line(engine, "0,502,0,25,50.00");

    REQUIRE(engine.sink().events().size() == 3);
    CHECK(engine.sink().events()[0].type == OutboundMsgType::TradeEvent);
    CHECK(engine.sink().events()[1].type == OutboundMsgType::OrderPartiallyFilled);
    CHECK(engine.sink().events()[1].order_id == 502);
    CHECK(engine.sink().events()[1].quantity == 15);
    CHECK(engine.sink().events()[2].type == OutboundMsgType::OrderFullyFilled);
    CHECK(engine.sink().events()[2].order_id == 501);

    engine.sink().clear();

    // New Sell arrives for 15 @ 50.00; matches the resting remainder of 502
    feed_line(engine, "0,503,1,15,50.00");

    REQUIRE(engine.sink().events().size() == 3);
    CHECK(engine.sink().events()[0].type == OutboundMsgType::TradeEvent);
    CHECK(engine.sink().events()[0].quantity == 15);
    CHECK(engine.sink().events()[0].price == 500000);  // 50.00
    // Aggressive 503 fills
    CHECK(engine.sink().events()[1].type == OutboundMsgType::OrderFullyFilled);
    CHECK(engine.sink().events()[1].order_id == 503);
    // Resting 502 fills
    CHECK(engine.sink().events()[2].type == OutboundMsgType::OrderFullyFilled);
    CHECK(engine.sink().events()[2].order_id == 502);
  }

  SUBCASE("Cancel removes the order; repeated and unknown cancels are reported") {
    me::testing::CerrCapture err;
    engine.sink().clear();
    feed_line(engine, "0,601,0,100,75.25");
    CHECK(engine.book().contains(601));

    // Normal cancellation
    feed_line(engine, "1,601");
    CHECK_FALSE(engine.book().contains(601));
    CHECK(engine.sink().events().empty());  // No stdout for cancels

    // Duplicate cancel: safe no-op
    feed_line(engine, "1,601");
    CHECK(engine.sink().events().empty());

    // Unknown order cancel: safe no-op
    feed_line(engine, "1,999999");
    CHECK(engine.sink().events().empty());

    // A cancelled order can no longer be matched
    feed_line(engine, "0,602,1,100,75.25");
    CHECK(engine.sink().events().empty());

    CHECK(err.str() ==
          "Error: cancel for unknown order id 601\n"
          "Error: cancel for unknown order id 999999\n");
  }

  SUBCASE("Malformed lines are reported and processing continues") {
    std::ostringstream err_capture;

    // Malformed line with invalid characters
    feed_line(engine, "garbage_input_csv", err_capture);
    // Unknown message type
    feed_line(engine, "99,101,0,10,10.0", err_capture);
    // Missing fields
    feed_line(engine, "0,101,0", err_capture);
    // Invalid side
    feed_line(engine, "0,101,3,10,10.0", err_capture);
    // Zero quantity
    feed_line(engine, "0,101,0,0,10.0", err_capture);
    // Invalid price format
    feed_line(engine, "0,101,0,10,abc", err_capture);

    // One error line per rejected line, and no output
    CHECK(err_capture.str() ==
          "Error: invalid or unknown msg_type token 'garbage_input_csv'\n"
          "Error: invalid or unknown msg_type token '99'\n"
          "Error: invalid quantity token ''\n"
          "Error: invalid side token '3'\n"
          "Error: invalid quantity token '0'\n"
          "Error: invalid price token 'abc'\n");
    CHECK(engine.sink().events().empty());

    // Valid orders right after the errors are processed normally
    feed_line(engine, "0,701,1,5,10.00", err_capture);
    feed_line(engine, "0,702,0,5,10.00", err_capture);

    REQUIRE(engine.sink().events().size() == 3);
    CHECK(engine.sink().events()[0].type == OutboundMsgType::TradeEvent);
  }
}

}  // namespace me
