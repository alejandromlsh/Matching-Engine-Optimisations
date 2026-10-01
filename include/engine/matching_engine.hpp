#pragma once

#include <cassert>
#include <iostream>
#include <type_traits>
#include <utility>
#include <variant>

#include "common/book_types.hpp"
#include "common/output_sink.hpp"
#include "common/types.hpp"

namespace me {

// Book: any OrderBookLike book (common/book_types.hpp); Sink: any OutputSink
// (common/output_sink.hpp). Both are checked at compile time.
template <OrderBookLike Book, OutputSink Sink = StdoutSink>
class MatchingEngine {
 public:
  explicit MatchingEngine(Sink sink = Sink{}) : sink_(std::move(sink)) {}

  void process(const InboundMessage& msg) {
    std::visit(
        [this](const auto& concrete_message) {
          using T = std::decay_t<decltype(concrete_message)>;
          if constexpr (std::is_same_v<T, AddOrderRequest>) {
            handle_add_order(concrete_message);
          } else if constexpr (std::is_same_v<T, CancelOrderRequest>) {
            handle_cancel_order(concrete_message);
          }
        },
        msg);
  }

  void flush() { sink_.flush(); }

  [[nodiscard]] const Book& book() const noexcept { return book_; }

  [[nodiscard]] Sink& sink() noexcept { return sink_; }

  [[nodiscard]] const Sink& sink() const noexcept { return sink_; }

 private:
  void handle_add_order(const AddOrderRequest& request) {
    // Reject an id that is already resting. Checked before matching, so a
    // duplicate can never trade against the order that owns the id.
    if (book_.contains(request.order_id)) [[unlikely]] {
      std::cerr << "Error: duplicate order id " << request.order_id << ", order rejected\n";
      return;
    }
    Quantity aggressive_remaining = request.quantity;

    // Trade with the best opposite level while the incoming order crosses it.
    if (request.side == Side::Buy) {
      while (aggressive_remaining > 0) {
        const auto best_ask = book_.best_ask_price();
        // A buy crosses while its price is at or above the best ask.
        if (!best_ask.has_value() || request.price < best_ask.value()) {
          break;
        }
        execute_single_match(request.order_id, aggressive_remaining, Side::Sell);
      }
    } else {
      while (aggressive_remaining > 0) {
        const auto best_bid = book_.best_bid_price();
        // A sell crosses while its price is at or below the best bid.
        if (!best_bid.has_value() || request.price > best_bid.value()) {
          break;
        }
        execute_single_match(request.order_id, aggressive_remaining, Side::Buy);
      }
    }
    // Whatever is left rests in the book at the order's own price.
    if (aggressive_remaining > 0) {
      const RestResult rested = book_.add_resting_order(Order{.order_id = request.order_id,
                                                              .side = request.side,
                                                              .quantity = aggressive_remaining,
                                                              .price = request.price});
      if (rested != RestResult::Rested) [[unlikely]] {
        // A full pool can only reject an order that has not traded: a remainder
        // left after a trade means that trade fully filled a resting order,
        // which freed a slot. The probe limit can reject a remainder after
        // trades; those trades stand, and only the remainder is dropped.
        assert(rested != RestResult::BookFull || aggressive_remaining == request.quantity);
        report_rejected_remainder(request.order_id, rested);
      }
    }
  }

  static void report_rejected_remainder(OrderId order_id, RestResult reason) {
    if (reason == RestResult::BookFull) {
      std::cerr << "Error: order book full, remaining quantity of order " << order_id
                << " rejected\n";
    } else {
      std::cerr << "Error: order index probe limit reached, remaining quantity of order "
                << order_id << " rejected\n";
    }
  }

  void execute_single_match(OrderId aggressive_id, Quantity& aggressive_remaining,
                            Side resting_side) {
    // The book removes a fully filled resting order and its index entry itself.
    RestingFillResult match = book_.fill_best_resting(resting_side, aggressive_remaining);

    aggressive_remaining -= match.filled_quantity;
    // The trade is the smaller of the two quantities, so at least one of the two
    // orders is now fully filled (the assignment: every TradeEvent produces at
    // least one OrderFullyFilled and at most one OrderPartiallyFilled).
    assert(match.filled_quantity > 0);
    assert((aggressive_remaining == 0 || match.remaining_quantity == 0) &&
           "a trade fully fills at least one of the two orders");

    // Step 1: the trade, always at the resting order's price
    sink_.on_trade(match.filled_quantity, match.price);

    // Step 2: aggressive order status
    if (aggressive_remaining > 0) {
      sink_.on_order_partially_filled(aggressive_id, aggressive_remaining);
    } else {
      sink_.on_order_fully_filled(aggressive_id);
    }

    // Step 3: resting order status
    if (match.remaining_quantity > 0) {
      sink_.on_order_partially_filled(match.order_id, match.remaining_quantity);
    } else {
      sink_.on_order_fully_filled(match.order_id);
    }
  }

  void handle_cancel_order(const CancelOrderRequest& request) {
    if (!book_.cancel_order(request.order_id)) {
      std::cerr << "Error: cancel for unknown order id " << request.order_id << '\n';
    }
  }

  Book book_;
  Sink sink_;
};
}  // namespace me
