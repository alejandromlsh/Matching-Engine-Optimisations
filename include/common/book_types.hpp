#pragma once

#include <concepts>
#include <cstdint>
#include <optional>

#include "common/types.hpp"

namespace me {

// Shared by every order book implementation and by MatchingEngine.
struct Order {
  OrderId order_id{0};
  Side side{Side::Buy};
  Quantity quantity{0};
  Price price{0};
};

struct RestingFillResult {
  OrderId order_id{0};
  Price price{0};
  Quantity filled_quantity{0};
  Quantity remaining_quantity{0};
};

// Outcome of add_resting_order(). On any value other than Rested the book is
// left unchanged.
enum class RestResult : std::uint8_t {
  Rested,     // the order is in the book
  BookFull,   // no free slot in the order pool
  IndexFull,  // the order index cannot place the id within its probe-distance limit
};

// What MatchingEngine needs from an order book. Satisfied by OrderBook (the
// baseline) and by OptimisedOrderBook with any of its container choices.
template <typename B>
concept OrderBookLike =
    std::default_initializable<B> &&
    requires(B book, const B cbook, const Order& order, Side side, Quantity quantity, OrderId id) {
      { cbook.best_bid_price() } -> std::same_as<std::optional<Price>>;
      { cbook.best_ask_price() } -> std::same_as<std::optional<Price>>;
      { cbook.contains(id) } -> std::same_as<bool>;
      { book.add_resting_order(order) } -> std::same_as<RestResult>;
      // Precondition: the resting side is not empty.
      { book.fill_best_resting(side, quantity) } -> std::same_as<RestingFillResult>;
      { book.cancel_order(id) } -> std::same_as<bool>;
    };

}  // namespace me
