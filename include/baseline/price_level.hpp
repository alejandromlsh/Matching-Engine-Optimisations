#pragma once

#include <algorithm>
#include <deque>

#include "common/book_types.hpp"
#include "common/types.hpp"

namespace me {

struct LevelFillResult {
  OrderId order_id{0};
  Price price{0};
  Quantity filled_quantity{0};
  Quantity remaining_quantity{0};
};

class PriceLevel {
 public:
  explicit PriceLevel(Price price) : price_(price) {}

  Price price() const noexcept { return price_; }

  Quantity total_volume() const noexcept { return total_volume_; }

  bool empty() const noexcept { return orders_.empty(); }

  std::size_t order_count() const noexcept { return orders_.size(); }

  void add_order(const Order& order) {
    orders_.push_back(order);
    total_volume_ += order.quantity;
  }

  [[nodiscard]] const Order* peek_front() const noexcept {
    if (orders_.empty()) {
      return nullptr;
    }
    return &orders_.front();
  }

  // Fills up to max_quantity from the oldest order; a fully filled order leaves
  // the queue.
  LevelFillResult fill_front(Quantity max_quantity) noexcept {
    Order& front = orders_.front();
    const Quantity trade_quantity = std::min(max_quantity, front.quantity);
    front.quantity -= trade_quantity;
    total_volume_ -= trade_quantity;
    LevelFillResult result{.order_id = front.order_id,
                           .price = price_,
                           .filled_quantity = trade_quantity,
                           .remaining_quantity = front.quantity};

    // A fully filled order leaves the queue at once.
    if (front.quantity == 0) {
      orders_.pop_front();
    }
    return result;
  }

  // Removes the order with this id: a linear scan of the queue, O(N).
  bool erase_order(OrderId order_id) noexcept {
    for (auto it = orders_.begin(); it != orders_.end(); ++it) {
      if (it->order_id == order_id) {
        total_volume_ -= it->quantity;
        orders_.erase(it);
        return true;
      }
    }
    return false;
  }

 private:
  Price price_{0};
  Quantity total_volume_{0};
  std::deque<Order> orders_;
};
}  // namespace me
