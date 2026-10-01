#pragma once

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "common/book_types.hpp"
#include "common/types.hpp"
#include "containers/flat_hash_map.hpp"
#include "containers/tick_ladder.hpp"
#include "memory/slab_pool.hpp"
#include "optimised_book/container_concepts.hpp"
#include "optimised_book/intrusive_price_level.hpp"
#include "optimised_book/order_node.hpp"

namespace me {

// Same public interface as the baseline OrderBook, so MatchingEngine works with
// either. Orders and price levels live in fixed-capacity slab pools; each level
// is an intrusive FIFO of order indices, so a cancel unlinks in O(1). The order
// index is an open-addressing hash map sized for the pool, and each side's price
// ladder is a tick-indexed array with a bitmap, so finding, creating and
// removing price levels is O(1) and nothing on the hot path allocates memory.
//
// Both containers are template parameters, so the book can also be built with
// the standard containers (StdHashMap, StdMapLadder); the tests and bench_latency
// use StdMapLadder as the reference for TickLadder.
template <OrderIndexMap OrderIndex = FlatHashMap<OrderId, SlabPool<OrderNode>::Index>,
          template <Side> class Ladder = TickLadder>
  requires PriceLadder<Ladder<Side::Buy>> && PriceLadder<Ladder<Side::Sell>>
class OptimisedOrderBook {
 public:
  using Index = SlabPool<OrderNode>::Index;

  static constexpr std::size_t kDefaultMaxOrders = std::size_t{1} << 20;  // ~1M resting orders

  // A live level always holds at least one live order, so a level pool with the
  // same capacity as the order pool can never run out first.
  explicit OptimisedOrderBook(std::size_t max_orders = kDefaultMaxOrders)
      : orders_(max_orders), levels_(max_orders), order_index_(max_orders) {}

  [[nodiscard]] std::optional<Price> best_bid_price() const noexcept { return best_of(bids_); }

  [[nodiscard]] std::optional<Price> best_ask_price() const noexcept { return best_of(asks_); }

  // For tests: the oldest order at the best price of `side`, or nullptr.
  [[nodiscard]] const OrderNode* peek_best_resting(Side side) const noexcept {
    return (side == Side::Buy) ? peek_of(bids_) : peek_of(asks_);
  }

  // Returns BookFull if the order pool is full, IndexFull if the order index
  // cannot place the id; the book is then left unchanged. Precondition:
  // order.order_id is not resting (the engine rejects duplicates before matching).
  [[nodiscard]] RestResult add_resting_order(const Order& order) {
    const Index node_idx = orders_.allocate(
        OrderNode{.order_id = order.order_id, .quantity = order.quantity, .side = order.side});
    if (node_idx == kInvalidIndex) [[unlikely]] {
      return RestResult::BookFull;
    }
    // The index is sized for the pool, so this fails only if a probe sequence
    // would exceed FlatHashMap::kMaxDist. Undo the allocation so the book stays
    // consistent.
    if (!order_index_.insert_unique(order.order_id, node_idx)) [[unlikely]] {
      orders_.deallocate(node_idx);
      return RestResult::IndexFull;
    }

    const Index level_idx = (order.side == Side::Buy) ? find_or_create_level(bids_, order.price)
                                                      : find_or_create_level(asks_, order.price);
    orders_[node_idx].level_idx = level_idx;
    levels_[level_idx].append(node_idx, orders_);
    return RestResult::Rested;
  }

  // Fills up to max_quantity from the oldest order at the best price of
  // resting_side. Precondition: that side is not empty.
  RestingFillResult fill_best_resting(Side resting_side, Quantity max_quantity) {
    return (resting_side == Side::Buy) ? fill_from_ladder(bids_, max_quantity)
                                       : fill_from_ladder(asks_, max_quantity);
  }

  // Returns false if order_id is not resting in the book.
  bool cancel_order(OrderId order_id) {
    const std::optional<Index> found = order_index_.take(order_id);  // find + erase, one probe
    if (!found) {
      return false;
    }
    const Index node_idx = *found;

    // Read what we need from the node before it goes back to the pool:
    // deallocate() reuses its first bytes for the free list.
    const Index level_idx = orders_[node_idx].level_idx;
    const Side side = orders_[node_idx].side;

    IntrusivePriceLevel& level = levels_[level_idx];
    level.erase(node_idx, orders_);
    orders_.deallocate(node_idx);

    if (level.empty()) {
      if (side == Side::Buy) {
        bids_.erase(level.price);
      } else {
        asks_.erase(level.price);
      }
      levels_.deallocate(level_idx);
    }
    return true;
  }

  [[nodiscard]] bool contains(OrderId order_id) const noexcept {
    return order_index_.contains(order_id);
  }

 private:
  // Templates because bids_ and asks_ are different types (Ladder<Buy> vs Ladder<Sell>).
  template <typename SideLadder>
  static std::optional<Price> best_of(const SideLadder& ladder) noexcept {
    if (ladder.empty()) {
      return std::nullopt;
    }
    return ladder.best_price();
  }

  template <typename SideLadder>
  const OrderNode* peek_of(const SideLadder& ladder) const noexcept {
    if (ladder.empty()) {
      return nullptr;
    }
    return &orders_[levels_[ladder.best_level()].head_order_idx];
  }

  template <typename SideLadder>
  Index find_or_create_level(SideLadder& ladder, Price price) {
    Index level_idx = ladder.find(price);
    if (level_idx == kInvalidIndex) {
      level_idx = levels_.allocate(IntrusivePriceLevel{.price = price});
      assert(level_idx != kInvalidIndex && "level pool cannot be full while the order pool is not");
      ladder.insert(price, level_idx);
    }
    return level_idx;
  }

  template <typename SideLadder>
  RestingFillResult fill_from_ladder(SideLadder& ladder, Quantity max_quantity) {
    assert(!ladder.empty());
    const Index level_idx = ladder.best_level();
    IntrusivePriceLevel& level = levels_[level_idx];

    const Index node_idx = level.head_order_idx;
    const OrderNode& node = orders_[node_idx];
    const Quantity traded = std::min(max_quantity, node.quantity);

    const RestingFillResult result{.order_id = node.order_id,
                                   .price = level.price,
                                   .filled_quantity = traded,
                                   .remaining_quantity = node.quantity - traded};

    if (result.remaining_quantity > 0) {
      level.reduce(node_idx, traded, orders_);
    } else {
      level.erase(node_idx, orders_);
      [[maybe_unused]] const bool erased = order_index_.erase(result.order_id);
      assert(erased && "a resting order is always in the index");
      orders_.deallocate(node_idx);
      if (level.empty()) {
        ladder.erase_best();
        levels_.deallocate(level_idx);
      }
    }
    return result;
  }

  SlabPool<OrderNode> orders_;
  SlabPool<IntrusivePriceLevel> levels_;

  Ladder<Side::Buy> bids_;   // price -> level index, best (highest) first
  Ladder<Side::Sell> asks_;  // price -> level index, best (lowest) first

  OrderIndex order_index_;  // order id -> node index
};

}  // namespace me
