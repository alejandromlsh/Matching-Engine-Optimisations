#pragma once

#include <map>
#include <optional>
#include <unordered_map>

#include "baseline/price_level.hpp"
#include "common/book_types.hpp"
#include "common/types.hpp"

namespace me {

class OrderBook {
 public:
  // Best bid: the highest buy price, if any.
  [[nodiscard]] std::optional<Price> best_bid_price() const noexcept {
    if (bids_.empty()) {
      return std::nullopt;
    }
    return bids_.begin()->first;
  }

  // Best ask: the lowest sell price, if any.
  [[nodiscard]] std::optional<Price> best_ask_price() const noexcept {
    if (asks_.empty()) {
      return std::nullopt;
    }
    return asks_.begin()->first;
  }

  // For tests: the oldest order at the best price of `side`, or nullptr.
  [[nodiscard]] const Order* peek_best_resting(Side side) const noexcept {
    if (side == Side::Buy) {
      if (bids_.empty()) {
        return nullptr;
      }
      return bids_.begin()->second.peek_front();

    } else {
      if (asks_.empty()) {
        return nullptr;
      }
      return asks_.begin()->second.peek_front();
    }
  }

  // Always succeeds: the baseline grows its containers on demand. (Returns a
  // RestResult only to match the interface MatchingEngine expects, OrderBookLike.)
  [[nodiscard]] RestResult add_resting_order(const Order& order) {
    if (order.side == Side::Buy) {
      auto [it, _] = bids_.try_emplace(order.price, order.price);
      it->second.add_order(order);
    } else {
      auto [it, _] = asks_.try_emplace(order.price, order.price);
      it->second.add_order(order);
    }
    order_locator_[order.order_id] = {.price = order.price, .side = order.side};
    return RestResult::Rested;
  }

  // Fills up to max_quantity from the oldest order at the best price of
  // resting_side; a fully filled order leaves the index and the queue, and an
  // emptied level leaves the ladder. Precondition: that side is not empty.
  RestingFillResult fill_best_resting(Side resting_side, Quantity max_quantity) {
    if (resting_side == Side::Buy) {
      return fill_from_ladder(bids_, max_quantity);
    } else {
      return fill_from_ladder(asks_, max_quantity);
    }
  }

  bool cancel_order(OrderId order_id) {
    auto it = order_locator_.find(order_id);
    if (it == order_locator_.end()) {
      return false;
    }

    const auto [price, side] = it->second;
    order_locator_.erase(it);

    if (side == Side::Buy) {
      return remove_from_ladder(bids_, price, order_id);
    } else {
      return remove_from_ladder(asks_, price, order_id);
    }
  }

  [[nodiscard]] bool contains(OrderId order_id) const noexcept {
    return order_locator_.contains(order_id);
  }

 private:
  struct OrderLocation {
    Price price;
    Side side;
  };

  // Templates because bids_ and asks_ are different types (different comparators).
  template <typename Ladder>
  RestingFillResult fill_from_ladder(Ladder& ladder, Quantity max_quantity) {
    auto level_it = ladder.begin();
    PriceLevel& level = level_it->second;

    LevelFillResult fill = level.fill_front(max_quantity);

    if (fill.remaining_quantity == 0) {
      order_locator_.erase(fill.order_id);
    }

    if (level.empty()) {
      ladder.erase(level_it);
    }

    return RestingFillResult{.order_id = fill.order_id,
                             .price = fill.price,
                             .filled_quantity = fill.filled_quantity,
                             .remaining_quantity = fill.remaining_quantity};
  }

  template <typename Ladder>
  bool remove_from_ladder(Ladder& ladder, Price price, OrderId order_id) {
    auto level_it = ladder.find(price);
    if (level_it == ladder.end()) {
      return false;
    }
    bool removed = level_it->second.erase_order(order_id);
    if (removed && level_it->second.empty()) {
      ladder.erase(level_it);
    }
    return removed;
  }

  // Bids, best (highest) first.
  std::map<Price, PriceLevel, std::greater<Price>> bids_;
  // Asks, best (lowest) first.
  std::map<Price, PriceLevel, std::less<Price>> asks_;

  // Order id -> price and side, to find the level of a cancelled order.
  std::unordered_map<OrderId, OrderLocation> order_locator_;
};
}  // namespace me
